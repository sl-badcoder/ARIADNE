#ifndef __UVM_ARIADNE_POLICY_H__
#define __UVM_ARIADNE_POLICY_H__

#include "nvtypes.h"

#define UVM_ARIADNE_BATCH_BLOCK_LIMIT 256
#define UVM_ARIADNE_UTLB_HISTORY 16
#define UVM_ARIADNE_SD_WINDOW    100
#define UVM_ARIADNE_PRESSURE_IDLE (-9900)
#define UVM_ARIADNE_PRESSURE_EVICT 6000

typedef struct
{
    NvU8 ids[UVM_ARIADNE_UTLB_HISTORY];
    NvU8 next;
    NvU8 degree;
    NvU8 degree_change;
} uvm_ariadne_utlb_history_t;

typedef struct
{
    NvU8 samples[UVM_ARIADNE_SD_WINDOW];
    NvU8 next;
    NvU16 sum;
} uvm_ariadne_sd_window_t;

typedef struct
{
    NvU64 active_bytes;
    NvU64 capacity_bytes;
} uvm_ariadne_working_set_t;

static inline unsigned uvm_ariadne_average_sd_tenths(const uvm_ariadne_sd_window_t *window)
{
    return window->sum / (UVM_ARIADNE_SD_WINDOW / 10);
}

static inline unsigned uvm_ariadne_low_sharing(const uvm_ariadne_sd_window_t *window, unsigned max_average_tenths)
{
    return uvm_ariadne_average_sd_tenths(window) <= max_average_tenths;
}

typedef struct
{
    NvU32 previous_pma_free;
    NvS32 expected_returned_roots;
    NvS32 returned_roots_delta;
} uvm_ariadne_free_roots_t;

static inline void uvm_ariadne_note_first_chunk(uvm_ariadne_free_roots_t *state)
{
    state->returned_roots_delta = (NvS32)((NvU32)state->returned_roots_delta + 1U);
}

static inline unsigned uvm_ariadne_should_pre_evict(uvm_ariadne_free_roots_t *state,
                                                     NvU64 pma_free,
                                                     NvU32 pmm_free,
                                                     unsigned pipeline_enabled)
{
    unsigned evict;

    if (state->previous_pma_free != pma_free) {
        state->expected_returned_roots = pma_free ? 0 : (NvS32)state->previous_pma_free;
        state->previous_pma_free = (NvU32)pma_free;
        state->returned_roots_delta = 0;
    }
    if (!pipeline_enabled)
        return 0;

    evict = !pma_free &&
            (state->expected_returned_roots - state->returned_roots_delta < 2 || pmm_free < 2);
    state->returned_roots_delta = (NvS32)((NvU32)state->expected_returned_roots - pmm_free);
    return evict;
}

// The artifact computes a signed budget from unsigned block counters.
static inline NvS32 uvm_ariadne_blocks_to_pin(NvU32 active, NvU32 used, NvU32 pinned, unsigned adjustment)
{
    NvS32 remaining = (NvS32)(active - used - pinned);

    if (remaining)
        remaining = (NvS32)((NvU32)remaining + adjustment);
    return remaining;
}

static inline NvU32 uvm_ariadne_unpin_scan_limit(NvU32 pinned)
{
    NvU32 decay = (pinned >> 8) + (NvU32)(((NvU64)pinned * pinned) >> 21);

    return decay < 99 ? 100 - decay : 1;
}

// The artifact evaluates the duration in 32-bit unsigned arithmetic.
static inline NvU32 uvm_ariadne_pin_duration(unsigned pin_ms, NvU32 active_blocks, NvU8 pin_count)
{
    NvU32 duration = pin_ms * (1000000U / 2000U) * active_blocks;
    NvU32 minimum = pin_ms * 1000000U;

    if (duration < minimum)
        duration = minimum;
    if (pin_count > 1)
        duration *= 5;
    return duration;
}

// The artifact stores byte-sized IDs and stops scanning at the first zero.
static inline void uvm_ariadne_add_utlb(uvm_ariadne_utlb_history_t *history, NvU32 id)
{
    unsigned i;
    NvU8 previous_degree = history->degree;
    unsigned unique = history->ids[history->next] != 0;

    for (i = 0; i < UVM_ARIADNE_UTLB_HISTORY && history->ids[i]; ++i) {
        if (i != history->next && history->ids[i] == history->ids[history->next]) {
            unique = 0;
            break;
        }
    }
    history->degree -= unique;

    history->ids[history->next] = id;
    unique = 1;
    for (i = 0; i < UVM_ARIADNE_UTLB_HISTORY && history->ids[i]; ++i) {
        if (i != history->next && history->ids[i] == id) {
            unique = 0;
            break;
        }
    }
    history->degree += unique;
    if (history->degree != previous_degree && history->degree_change < 40)
        ++history->degree_change;
    else if (history->degree == previous_degree && history->degree_change)
        --history->degree_change;
    history->next = (history->next + 1) % UVM_ARIADNE_UTLB_HISTORY;
}

static inline void uvm_ariadne_sample_sd(uvm_ariadne_sd_window_t *window, NvU8 degree)
{
    window->sum -= window->samples[window->next];
    window->samples[window->next] = degree;
    window->sum += degree;
    window->next = (window->next + 1) % UVM_ARIADNE_SD_WINDOW;
}

static inline int uvm_ariadne_decay_pressure(int pressure, const uvm_ariadne_sd_window_t *changes)
{
    if (pressure > UVM_ARIADNE_PRESSURE_IDLE)
        pressure -= (int)uvm_ariadne_average_sd_tenths(changes) + 1;
    return pressure;
}

#endif
