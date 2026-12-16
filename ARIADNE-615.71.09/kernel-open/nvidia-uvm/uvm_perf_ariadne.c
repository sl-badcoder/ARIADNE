#include "uvm_perf_ariadne.h"
#include "uvm_api.h"
#include "uvm_gpu.h"
#include "uvm_global.h"
#include "uvm_va_block.h"
#include "uvm_va_space.h"

static unsigned uvm_perf_ariadne_enable = 1;
module_param(uvm_perf_ariadne_enable, uint, S_IRUGO);

static unsigned uvm_ariadne_zero_copy_ms = 100;
module_param(uvm_ariadne_zero_copy_ms, uint, S_IRUGO);
module_param_named(uvm_dynzero_pintime, uvm_ariadne_zero_copy_ms, uint, S_IRUGO);
MODULE_PARM_DESC(uvm_ariadne_zero_copy_ms, "CPU pin duration in ms (0 disables)");

static unsigned uvm_dynzero_unpin_period = 40;
module_param(uvm_dynzero_unpin_period, uint, S_IRUGO);

static unsigned uvm_dynzero_thr_avg_sd = 15;
module_param(uvm_dynzero_thr_avg_sd, uint, S_IRUGO);
MODULE_PARM_DESC(uvm_dynzero_thr_avg_sd, "Maximum average sharing degree in tenths for zero-copy admission");

static unsigned uvm_perf_SD_coeff_evictqueue = 1000000;
module_param(uvm_perf_SD_coeff_evictqueue, uint, S_IRUGO);

static unsigned uvm_dynzero_aggradjust = 20;
module_param(uvm_dynzero_aggradjust, uint, S_IRUGO);
MODULE_PARM_DESC(uvm_dynzero_aggradjust, "Extra 2 MiB blocks in the low-sharing zero-copy budget");

#define UVM_ARIADNE_ACTIVE_GRACE_NS 500000000ULL

static void ariadne_activate_locked(uvm_gpu_t *gpu, uvm_va_block_gpu_state_t *state, NvU64 bytes)
{
    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    if (state->ariadne_active_bytes)
        return;

    state->ariadne_thrashed = atomic64_read(&state->ariadne_block->ariadne_last_migration) != 0;
    state->ariadne_active_bytes = bytes;
    gpu->ariadne_working_set.active_bytes += bytes;
    ++gpu->ariadne_active_count;
    list_add_tail(&state->ariadne_active_node, &gpu->ariadne_active_blocks);
}

static void ariadne_remove_pin_locked(uvm_gpu_t *gpu, uvm_va_block_gpu_state_t *state)
{
    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    if (state->ariadne_pin_deadline) {
        --gpu->ariadne_pinned_count;
        ++gpu->ariadne_unpin_events;
        state->ariadne_pin_deadline = 0;
    }
    list_del_init(&state->ariadne_pin_node);
}

static void ariadne_remove_active_locked(uvm_gpu_t *gpu, uvm_va_block_gpu_state_t *state)
{
    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    if (!state->ariadne_active_bytes)
        return;

    gpu->ariadne_working_set.active_bytes -= state->ariadne_active_bytes;
    --gpu->ariadne_active_count;
    state->ariadne_active_bytes = 0;
    list_del_init(&state->ariadne_active_node);
}

void uvm_perf_ariadne_residency(uvm_gpu_t *gpu, uvm_va_block_t *block, bool resident)
{
    uvm_va_block_gpu_state_t *state = uvm_va_block_gpu_state_get(block, gpu->id);

    uvm_assert_mutex_locked(&block->lock);
    if (!uvm_perf_ariadne_enabled() || uvm_va_block_is_hmm(block) || !state)
        return;
    uvm_spin_lock(&gpu->pmm.list_lock);
    state->ariadne_resident = resident;

    uvm_spin_unlock(&gpu->pmm.list_lock);
}

static void ariadne_unpin_selected(uvm_gpu_t *gpu)
{
    uvm_pmm_gpu_t *pmm = &gpu->pmm;
    uvm_va_block_gpu_state_t *state, *next;
    NvU64 now = nv_ktime_get_raw_ns();
    NvU32 remaining;
    bool unmaps_queued = false;

    uvm_spin_lock(&pmm->list_lock);
    if (!pmm->ariadne.stopping && !pmm->ariadne.servicing_faults) {
        remaining = uvm_ariadne_unpin_scan_limit(gpu->ariadne_unpin_count_snapshot);
        list_for_each_entry_safe(state, next, &gpu->ariadne_selected_blocks, ariadne_pin_node) {
            if (!remaining)
                break;
            --remaining;
            if (state->ariadne_pin_deadline < now) {
                ariadne_remove_pin_locked(gpu, state);
                uvm_va_block_queue_eviction_mappings(state->ariadne_block);
                unmaps_queued = true;
            }
        }

        if (unmaps_queued) {
            reinit_completion(&pmm->ariadne.unpin_done);
            pmm->ariadne.unpin_in_progress = true;
        }
    }
    uvm_spin_unlock(&pmm->list_lock);

    if (unmaps_queued)
        nv_kthread_q_flush(&g_uvm_global.global_q);

    uvm_spin_lock(&pmm->list_lock);
    if (unmaps_queued) {
        pmm->ariadne.unpin_in_progress = false;
        complete_all(&pmm->ariadne.unpin_done);
    }
    if (!pmm->ariadne.stopping)
        schedule_delayed_work(&gpu->ariadne_unpin_work, msecs_to_jiffies(uvm_dynzero_unpin_period));
    uvm_spin_unlock(&pmm->list_lock);
}

void uvm_perf_ariadne_start_unpin_locked(uvm_gpu_t *gpu)
{
    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    if (!gpu->pmm.ariadne.unpin_started) {
        gpu->pmm.ariadne.unpin_started = true;
        schedule_delayed_work(&gpu->ariadne_unpin_work, msecs_to_jiffies(uvm_dynzero_unpin_period));
    }
}

void uvm_perf_ariadne_unpin_work(struct work_struct *work)
{
    uvm_gpu_t *gpu = container_of(to_delayed_work(work), uvm_gpu_t, ariadne_unpin_work);

    UVM_ENTRY_VOID(ariadne_unpin_selected(gpu));
}

bool uvm_perf_ariadne_select_blocks_locked(uvm_gpu_t *gpu)
{
    uvm_va_block_gpu_state_t *state, *next;
    NvU64 now = nv_ktime_get_raw_ns();
    unsigned adjustment;
    NvS32 budget;
    bool selected = false;

    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    gpu->ariadne_unpin_count_snapshot = gpu->ariadne_pinned_count;

    if (!uvm_ariadne_zero_copy_ms)
        return false;

    adjustment = uvm_ariadne_eviction_enable &&
                 uvm_ariadne_average_sd_tenths(&gpu->ariadne_sd_window) < uvm_dynzero_thr_avg_sd ?
                 uvm_dynzero_aggradjust : 0;
    budget = uvm_ariadne_blocks_to_pin(gpu->ariadne_active_count,
                                       gpu->ariadne_used_root_count,
                                       gpu->ariadne_pinned_count,
                                       adjustment);
    list_for_each_entry_safe(state, next, &gpu->ariadne_pin_candidates, ariadne_pin_node) {
        if (budget <= 0)
            break;

        ++state->ariadne_pin_epochs;
        state->ariadne_pin_deadline = now + uvm_ariadne_pin_duration(uvm_ariadne_zero_copy_ms,
                                                                    gpu->ariadne_active_count,
                                                                    state->ariadne_pin_epochs);
        atomic64_set(&state->ariadne_block->ariadne_last_migration, now);
        list_move_tail(&state->ariadne_pin_node, &gpu->ariadne_selected_blocks);
        ++gpu->ariadne_pinned_count;
        ++gpu->ariadne_pin_events;
        uvm_va_block_queue_eviction_mappings(state->ariadne_block);
        selected = true;
        --budget;
    }
    return selected;
}

void uvm_perf_ariadne_age_locked(uvm_gpu_t *gpu, NvU64 now)
{
    uvm_va_block_gpu_state_t *state, *next;

    uvm_assert_spinlock_locked(&gpu->pmm.list_lock);
    list_for_each_entry_safe(state, next, &gpu->ariadne_active_blocks, ariadne_active_node) {
        NvU64 last_migration = atomic64_read(&state->ariadne_block->ariadne_last_migration);

        if (!state->ariadne_resident && !state->ariadne_pin_deadline &&
            now > last_migration && now - last_migration > UVM_ARIADNE_ACTIVE_GRACE_NS)
            ariadne_remove_active_locked(gpu, state);
    }
}

void uvm_perf_ariadne_forget(uvm_gpu_t *gpu, uvm_va_block_t *block)
{
    uvm_va_block_gpu_state_t *state = uvm_va_block_gpu_state_get(block, gpu->id);

    uvm_assert_mutex_locked(&block->lock);
    if (!state)
        return;
    uvm_spin_lock(&gpu->pmm.list_lock);
    ariadne_remove_active_locked(gpu, state);
    ariadne_remove_pin_locked(gpu, state);
    uvm_spin_unlock(&gpu->pmm.list_lock);
}

NV_STATUS uvm_perf_ariadne_prepare_split(uvm_va_block_t *block, uvm_va_block_context_t *context)
{
    uvm_va_space_t *va_space = uvm_va_block_get_va_space(block);
    uvm_gpu_id_t id;

    uvm_assert_mutex_locked(&block->lock);
    uvm_assert_rwsem_locked_write(&va_space->lock);

    // A selected block is tracked by one descriptor and one mapping lifetime.
    // Retire that mapping before either half can become independently managed.
    for_each_gpu_id_in_mask(id, &va_space->registered_gpus) {
        uvm_va_block_gpu_state_t *state = uvm_va_block_gpu_state_get(block, id);
        uvm_gpu_t *gpu;

        if (!state)
            continue;

        if (state->ariadne_mapped) {
            uvm_tracker_t tracker = UVM_TRACKER_INIT();
            NV_STATUS status, wait_status;

            status = uvm_va_block_unmap(block, context, id, uvm_va_block_region_from_block(block), NULL, &tracker);
            wait_status = uvm_tracker_wait_deinit(&tracker);
            if (status != NV_OK || wait_status != NV_OK)
                return status == NV_OK ? wait_status : status;
            state->ariadne_mapped = false;
        }

        gpu = uvm_gpu_get(id);
        uvm_spin_lock(&gpu->pmm.list_lock);
        ariadne_remove_pin_locked(gpu, state);
        uvm_spin_unlock(&gpu->pmm.list_lock);
    }

    return NV_OK;
}

void uvm_perf_ariadne_split(uvm_gpu_t *gpu, uvm_va_block_t *existing, uvm_va_block_t *new_block, NvU64 existing_bytes)
{
    uvm_va_block_gpu_state_t *old_state = uvm_va_block_gpu_state_get(existing, gpu->id);
    uvm_va_block_gpu_state_t *new_state = uvm_va_block_gpu_state_get(new_block, gpu->id);

    uvm_assert_mutex_locked(&existing->lock);
    uvm_assert_mutex_locked(&new_block->lock);
    new_state->ariadne_pin_epochs = old_state->ariadne_pin_epochs;

    uvm_spin_lock(&gpu->pmm.list_lock);
    if (old_state->ariadne_active_bytes) {
        // Splitting preserves total active bytes, including partial blocks.
        UVM_ASSERT(old_state->ariadne_active_bytes == existing_bytes + uvm_va_block_size(new_block));
        old_state->ariadne_active_bytes = existing_bytes;
        new_state->ariadne_active_bytes = uvm_va_block_size(new_block);
        ++gpu->ariadne_active_count;
        list_add(&new_state->ariadne_active_node, &old_state->ariadne_active_node);
    }
    old_state->ariadne_resident = !uvm_page_mask_empty(&old_state->resident);
    new_state->ariadne_resident = !uvm_page_mask_empty(&new_state->resident);
    uvm_spin_unlock(&gpu->pmm.list_lock);
}

bool uvm_perf_ariadne_enabled(void)
{
    return uvm_perf_ariadne_enable != 0;
}

void uvm_perf_ariadne_record_utlb(uvm_va_block_t *block, NvU32 utlb_id)
{
    uvm_assert_mutex_locked(&block->lock);
    if (uvm_perf_ariadne_enabled())
        uvm_ariadne_add_utlb(&block->ariadne_history, utlb_id);
}

void uvm_perf_ariadne_sample_sharing(uvm_gpu_t *gpu, uvm_va_block_t *block)
{
    uvm_assert_mutex_locked(&block->lock);
    if (!uvm_perf_ariadne_enabled())
        return;

    uvm_spin_lock(&gpu->pmm.list_lock);
    uvm_ariadne_sample_sd(&gpu->ariadne_sd_window, block->ariadne_history.degree);
    uvm_ariadne_sample_sd(&gpu->ariadne_sd_change_window, block->ariadne_history.degree_change);
    gpu->ariadne_pressure = uvm_ariadne_decay_pressure(gpu->ariadne_pressure, &gpu->ariadne_sd_change_window);
    uvm_spin_unlock(&gpu->pmm.list_lock);
}

void uvm_perf_ariadne_record_allocation(uvm_gpu_t *gpu, uvm_va_block_t *block)
{
    uvm_va_block_gpu_state_t *state;

    if (!uvm_perf_ariadne_enabled())
        return;

    uvm_assert_mutex_locked(&block->lock);
    state = uvm_va_block_gpu_state_get(block, gpu->id);
    if (!state || uvm_va_block_is_hmm(block))
        return;

    uvm_spin_lock(&gpu->pmm.list_lock);
    state->ariadne_resident = true;
    if (!state->ariadne_pin_deadline)
        list_del_init(&state->ariadne_pin_node);
    ariadne_activate_locked(gpu, state, uvm_va_block_size(block));
    uvm_spin_unlock(&gpu->pmm.list_lock);
}

void uvm_perf_ariadne_record_eviction(uvm_gpu_t *gpu, uvm_va_block_t *block)
{
    uvm_va_block_gpu_state_t *state;

    if (!uvm_perf_ariadne_enabled())
        return;

    uvm_assert_mutex_locked(&block->lock);
    state = uvm_va_block_gpu_state_get(block, gpu->id);
    if (!state || uvm_va_block_is_hmm(block) || uvm_page_mask_empty(&state->evicted))
        return;

    uvm_spin_lock(&gpu->pmm.list_lock);
    atomic64_set(&block->ariadne_last_migration, nv_ktime_get_raw_ns());
    state->ariadne_resident = !uvm_page_mask_empty(&state->resident);
    if (uvm_ariadne_eviction_enable &&
        (uvm_ariadne_low_sharing(&gpu->ariadne_sd_window, uvm_dynzero_thr_avg_sd) ||
         gpu->ariadne_active_count > (gpu->ariadne_used_root_count * 11U) / 10U))
        state->ariadne_thrashed = true;

    if (!state->ariadne_resident) {
        if (!state->ariadne_thrashed) {
            ariadne_remove_active_locked(gpu, state);
            ariadne_remove_pin_locked(gpu, state);
        }
        else if (!state->ariadne_pin_deadline && list_empty(&state->ariadne_pin_node))
            list_add_tail(&state->ariadne_pin_node, &gpu->ariadne_pin_candidates);
    }
    uvm_spin_unlock(&gpu->pmm.list_lock);
}

NvU64 uvm_perf_ariadne_eviction_bias(uvm_gpu_t *gpu, uvm_va_block_t *block)
{
    uvm_va_block_gpu_state_t *state = uvm_va_block_gpu_state_get(block, gpu->id);

    uvm_assert_mutex_locked(&block->lock);
    if (!uvm_perf_ariadne_enabled() || !state)
        return 0;
    // The artifact multiplies two 32-bit unsigned operands before shifting.
    return (uvm_perf_SD_coeff_evictqueue * (NvU32)block->ariadne_history.degree) >> 4;
}
