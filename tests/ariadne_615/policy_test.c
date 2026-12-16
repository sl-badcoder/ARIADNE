#include <assert.h>
#include <stdio.h>

#include "uvm_ariadne_policy.h"

static void test_utlb_history(void)
{
    uvm_ariadne_utlb_history_t history = {0};
    unsigned i;

    uvm_ariadne_add_utlb(&history, 1);
    uvm_ariadne_add_utlb(&history, 1);
    assert(history.degree == 1);
    uvm_ariadne_add_utlb(&history, 0);
    uvm_ariadne_add_utlb(&history, 2);
    uvm_ariadne_add_utlb(&history, 2);
    // The scan stops at ID zero, so it misses the first occurrence of 2.
    assert(history.degree == 4);
    uvm_ariadne_add_utlb(&history, 257);
    assert(history.ids[5] == 1 && history.degree == 5);

    history = (uvm_ariadne_utlb_history_t){0};
    for (i = 1; i <= UVM_ARIADNE_UTLB_HISTORY; ++i)
        uvm_ariadne_add_utlb(&history, i);
    assert(history.next == 0 && history.degree == UVM_ARIADNE_UTLB_HISTORY);
    uvm_ariadne_add_utlb(&history, 2);
    assert(history.degree == UVM_ARIADNE_UTLB_HISTORY - 1);
}

static void test_sharing_change_pressure(void)
{
    uvm_ariadne_utlb_history_t history = { .degree_change = 10 };
    uvm_ariadne_sd_window_t changes = {0};
    unsigned i;

    uvm_ariadne_add_utlb(&history, 1);
    assert(history.degree_change == 11);
    uvm_ariadne_add_utlb(&history, 1);
    assert(history.degree_change == 10);
    for (i = 0; i < 50; ++i)
        uvm_ariadne_add_utlb(&history, 0);
    assert(history.degree_change == 40);

    uvm_ariadne_sample_sd(&changes, history.degree_change);
    assert(uvm_ariadne_average_sd_tenths(&changes) == 4);
    assert(uvm_ariadne_decay_pressure(UVM_ARIADNE_PRESSURE_EVICT, &changes) == 5995);
    assert(uvm_ariadne_decay_pressure(-9899, &changes) == -9904);
    assert(uvm_ariadne_decay_pressure(-9904, &changes) == -9904);
}

static void test_sd_window(void)
{
    uvm_ariadne_sd_window_t window = {0};
    unsigned i;

    assert(uvm_ariadne_average_sd_tenths(&window) == 0);
    uvm_ariadne_sample_sd(&window, 16);
    assert(uvm_ariadne_average_sd_tenths(&window) == 1);
    window = (uvm_ariadne_sd_window_t){0};
    for (i = 0; i < UVM_ARIADNE_SD_WINDOW; ++i)
        uvm_ariadne_sample_sd(&window, 16);
    assert(window.sum == UVM_ARIADNE_SD_WINDOW * 16 && window.next == 0);

    for (i = 0; i < UVM_ARIADNE_SD_WINDOW; ++i)
        uvm_ariadne_sample_sd(&window, 1);
    assert(window.sum == UVM_ARIADNE_SD_WINDOW);
    // Threshold 15 denotes 1.5 distinct uTLBs per sampled block.
    for (i = 0; i < 40; ++i)
        uvm_ariadne_sample_sd(&window, 2);
    assert(window.sum == 140);
    for (i = 0; i < 10; ++i)
        uvm_ariadne_sample_sd(&window, 2);
    assert(window.sum == 150);
    uvm_ariadne_sample_sd(&window, 10);
    assert(window.sum == 159 && uvm_ariadne_low_sharing(&window, 15));
    uvm_ariadne_sample_sd(&window, 2);
    assert(window.sum == 160 && !uvm_ariadne_low_sharing(&window, 15));
    for (i = 0; i < UVM_ARIADNE_SD_WINDOW; ++i)
        uvm_ariadne_sample_sd(&window, 1);
}

static void test_stream_against_recent_faults(void)
{
    uvm_ariadne_utlb_history_t history = {0};
    NvU32 recent[UVM_ARIADNE_UTLB_HISTORY] = {0};
    NvU32 random = 42;
    unsigned step;

    for (step = 0; step < 10000; ++step) {
        unsigned i, j, expected = 0;
        unsigned count = step + 1 < UVM_ARIADNE_UTLB_HISTORY ? step + 1 : UVM_ARIADNE_UTLB_HISTORY;
        random = random * 1664525U + 1013904223U;
        for (i = UVM_ARIADNE_UTLB_HISTORY - 1; i; --i)
            recent[i] = recent[i - 1];
        recent[0] = (random >> 16) % 8 + 1;
        uvm_ariadne_add_utlb(&history, recent[0]);
        for (i = 0; i < count; ++i) {
            for (j = 0; j < i && recent[j] != recent[i]; ++j)
                ;
            expected += j == i;
        }
        assert(history.degree == expected);
    }
}

static void test_pre_eviction(void)
{
    uvm_ariadne_free_roots_t state = {0};

    assert(!uvm_ariadne_should_pre_evict(&state, 8, 0, 1));
    assert(!uvm_ariadne_should_pre_evict(&state, 0, 3, 1));
    uvm_ariadne_note_first_chunk(&state);
    uvm_ariadne_note_first_chunk(&state);
    assert(uvm_ariadne_should_pre_evict(&state, 0, 3, 1));
    assert(uvm_ariadne_should_pre_evict(&state, 0, 1, 1));
    assert(uvm_ariadne_should_pre_evict(&state, 0, 3, 1));
    assert(!uvm_ariadne_should_pre_evict(&state, 0, 3, 1));
    assert(!uvm_ariadne_should_pre_evict(&state, 1, 0, 1));
    assert(!uvm_ariadne_should_pre_evict(&state, 0, 0, 0));
    assert(uvm_ariadne_should_pre_evict(&state, 0, 3, 1));
}

static void test_working_set_budget_and_duration(void)
{
    const unsigned pin_ms = 100;

    assert(uvm_ariadne_unpin_scan_limit(0) == 100);
    assert(uvm_ariadne_unpin_scan_limit(1024) == 96);
    assert(uvm_ariadne_unpin_scan_limit(32768) == 1);

    assert(uvm_ariadne_blocks_to_pin(100, 100, 0, 20) == 0);
    assert(uvm_ariadne_blocks_to_pin(95, 100, 0, 20) == 15);
    assert(uvm_ariadne_blocks_to_pin(75, 100, 0, 20) == -5);
    assert(uvm_ariadne_blocks_to_pin(130, 100, 5, 0) == 25);
    assert(uvm_ariadne_blocks_to_pin(130, 100, 5, 20) == 45);

    assert(uvm_ariadne_pin_duration(pin_ms, 1, 1) == 100000000U);
    assert(uvm_ariadne_pin_duration(pin_ms, 2000, 1) == 100000000U);
    assert(uvm_ariadne_pin_duration(pin_ms, 4000, 1) == 200000000U);
    assert(uvm_ariadne_pin_duration(pin_ms, 4000, 2) == 1000000000U);
    assert(uvm_ariadne_pin_duration(pin_ms, 2001, 1) == 100050000U);
    assert(uvm_ariadne_pin_duration(pin_ms, 20000, 2) == 705032704U);
    assert(uvm_ariadne_pin_duration(pin_ms, 86000, 1) == 100000000U);
    assert(uvm_ariadne_pin_duration(0, 1, 1) == 0);
}

int main(void)
{
    test_utlb_history();
    test_sharing_change_pressure();
    test_sd_window();
    test_stream_against_recent_faults();
    test_pre_eviction();
    test_working_set_budget_and_duration();
    puts("ARIADNE sharing and zero-copy policy tests passed");
    return 0;
}
