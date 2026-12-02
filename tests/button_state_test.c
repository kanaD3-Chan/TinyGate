#include <assert.h>
#include <stdio.h>
#include "button_state.h"

static void short_with_bounce(void)
{
    tg_button_state_t s; tg_button_state_init(&s,false,0,30,1000,0);
    assert(!tg_button_state_sample(&s,true,100));
    assert(!tg_button_state_sample(&s,false,110));
    assert(!tg_button_state_sample(&s,true,120));
    assert(!tg_button_state_sample(&s,true,149));
    assert(tg_button_state_sample(&s,true,150)==TG_BTN_EDGE_PRESS);
    assert(!tg_button_state_sample(&s,false,600));
    assert(!tg_button_state_sample(&s,true,610));
    assert(!tg_button_state_sample(&s,false,620));
    assert(tg_button_state_sample(&s,false,650)==(TG_BTN_SHORT|TG_BTN_EDGE_RELEASE));
    assert(s.held_ms==500);
    assert(!tg_button_state_sample(&s,false,2000));
}
static void one_long_no_short(void)
{
    tg_button_state_t s; tg_button_state_init(&s,false,0,30,1000,0);
    assert(!tg_button_state_sample(&s,true,100));
    assert(tg_button_state_sample(&s,true,130)==TG_BTN_EDGE_PRESS);
    assert(!tg_button_state_sample(&s,true,1099));
    assert(tg_button_state_sample(&s,true,1100)==TG_BTN_LONG);
    assert(!tg_button_state_sample(&s,true,2000));
    assert(!tg_button_state_sample(&s,false,2100));
    assert(tg_button_state_sample(&s,false,2130)==TG_BTN_EDGE_RELEASE);
    assert(s.held_ms==2000);
}
static void release_near_threshold(void)
{
    tg_button_state_t s; tg_button_state_init(&s,false,0,30,1000,0);
    tg_button_state_sample(&s,true,100);
    assert(tg_button_state_sample(&s,true,130)==TG_BTN_EDGE_PRESS);
    assert(!tg_button_state_sample(&s,false,1090));
    assert(tg_button_state_sample(&s,false,1120)==(TG_BTN_SHORT|TG_BTN_EDGE_RELEASE));
    assert(s.held_ms==990);
    tg_button_state_sample(&s,true,2000);
    assert(tg_button_state_sample(&s,true,2030)==TG_BTN_EDGE_PRESS);
    assert(!tg_button_state_sample(&s,false,3000));
    assert(tg_button_state_sample(&s,false,3030)==(TG_BTN_LONG|TG_BTN_EDGE_RELEASE));
    assert(!tg_button_state_sample(&s,false,4000));
}
static void boot_held_and_large_clock(void)
{
    tg_button_state_t s; tg_button_state_init(&s,true,0,30,1000,0);
    assert(!tg_button_state_sample(&s,true,2000));
    tg_button_state_sample(&s,false,2010);
    assert(!tg_button_state_sample(&s,false,2040));
    assert(s.armed && !s.stable);
    const uint64_t base=(uint64_t)UINT32_MAX+100;
    tg_button_state_sample(&s,true,base);
    assert(tg_button_state_sample(&s,true,base+30)==TG_BTN_EDGE_PRESS);
    assert(tg_button_state_sample(&s,true,base+1000)==TG_BTN_LONG);
    tg_button_state_sample(&s,false,base+(uint64_t)UINT32_MAX+100);
    assert(tg_button_state_sample(&s,false,base+(uint64_t)UINT32_MAX+130)==TG_BTN_EDGE_RELEASE);
    assert(s.held_ms==UINT32_MAX);
}
static uint8_t short_press(tg_button_state_t *state, uint64_t press, uint64_t release)
{
    assert(tg_button_state_sample(state, true, press) == 0);
    assert(tg_button_state_sample(state, true, press + 30) == TG_BTN_EDGE_PRESS);
    assert(tg_button_state_sample(state, false, release) == 0);
    return tg_button_state_sample(state, false, release + 30);
}

static void two_legacy_short_presses(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 0);
    assert(short_press(&state, 100, 160) == (TG_BTN_SHORT | TG_BTN_EDGE_RELEASE));
    assert(state.short_held_ms == 60);
    assert(short_press(&state, 210, 250) == (TG_BTN_SHORT | TG_BTN_EDGE_RELEASE));
    assert(state.short_held_ms == 40);
    assert(tg_button_state_sample(&state, false, 800) == 0);
}

static void double_click_detection(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    assert(short_press(&state, 210, 250) == (TG_BTN_DOUBLE | TG_BTN_EDGE_RELEASE));
    assert(state.held_ms == 40);
    assert(tg_button_state_sample(&state, false, 800) == 0);
}

static void double_click_timeout_to_short(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_sample(&state, false, 490) == 0);
    assert(tg_button_state_sample(&state, false, 540) == TG_BTN_SHORT);
    assert(state.short_held_ms == 60);
    assert(tg_button_state_sample(&state, false, 900) == 0);
}

static void second_click_at_window_boundary(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    // The second press is debounced exactly at the deadline, then released later.
    assert(short_press(&state, 460, 540) == (TG_BTN_DOUBLE | TG_BTN_EDGE_RELEASE));
    assert(tg_button_state_sample(&state, false, 800) == 0);
}

static void expired_click_does_not_replace_new_press_duration(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_sample(&state, true, 470) == 0);
    assert(tg_button_state_sample(&state, true, 500) == (TG_BTN_SHORT | TG_BTN_EDGE_PRESS));
    assert(state.short_held_ms == 60 && state.held_ms == 0);
    assert(tg_button_state_sample(&state, false, 510) == 0);
    assert(tg_button_state_sample(&state, false, 540) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_sample(&state, false, 850) == TG_BTN_SHORT);
    assert(state.short_held_ms == 40);
}

static void second_press_becoming_long_preserves_first_short(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_sample(&state, true, 210) == 0);
    assert(tg_button_state_sample(&state, true, 240) == TG_BTN_EDGE_PRESS);
    assert(tg_button_state_sample(&state, true, 600) == 0);
    assert(tg_button_state_sample(&state, true, 1210) == (TG_BTN_SHORT | TG_BTN_LONG));
    assert(state.short_held_ms == 60 && state.held_ms == 1000);
    assert(tg_button_state_sample(&state, false, 1400) == 0);
    assert(tg_button_state_sample(&state, false, 1430) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_sample(&state, false, 1800) == 0);
}

static void changing_window_flushes_pending_click(void)
{
    tg_button_state_t state;
    tg_button_state_init(&state, false, 0, 30, 1000, 300);
    assert(short_press(&state, 100, 160) == TG_BTN_EDGE_RELEASE);
    assert(tg_button_state_set_double_click(&state, 300) == 0);
    assert(tg_button_state_set_double_click(&state, 0) == TG_BTN_SHORT);
    assert(state.short_held_ms == 60);
    assert(tg_button_state_set_double_click(&state, 0) == 0);
    assert(short_press(&state, 210, 250) == (TG_BTN_SHORT | TG_BTN_EDGE_RELEASE));
    assert(tg_button_state_sample(&state, false, 800) == 0);
}

int main(void)
{
    short_with_bounce();
    one_long_no_short();
    release_near_threshold();
    boot_held_and_large_clock();
    two_legacy_short_presses();
    double_click_detection();
    double_click_timeout_to_short();
    second_click_at_window_boundary();
    expired_click_does_not_replace_new_press_duration();
    second_press_becoming_long_preserves_first_short();
    changing_window_flushes_pending_click();
    puts("11 button tests passed");
    return 0;
}
