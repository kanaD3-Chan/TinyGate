#include "button_state.h"

static uint32_t duration(uint64_t elapsed)
{
    return elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
}

static void clear_click(tg_button_state_t *state)
{
    state->waiting_second_click = false;
    state->second_pressed = false;
}

static uint8_t finish_first_click(tg_button_state_t *state)
{
    if (!state->waiting_second_click) {
        return 0;
    }
    state->short_held_ms = state->first_held_ms;
    clear_click(state);
    return TG_BTN_SHORT;
}

void tg_button_state_init(tg_button_state_t *state, bool pressed, uint64_t now,
                          uint32_t debounce_ms, uint32_t long_ms, uint32_t double_click_ms)
{
    *state = (tg_button_state_t){
        .stable = pressed,
        .candidate = pressed,
        .armed = !pressed,
        .candidate_since = now,
        .pressed_since = now,
        .debounce_ms = debounce_ms,
        .long_ms = long_ms,
        .double_click_ms = double_click_ms,
    };
}

uint8_t tg_button_state_set_double_click(tg_button_state_t *state, uint32_t double_click_ms)
{
    if (state->double_click_ms == double_click_ms) {
        return 0;
    }
    state->double_click_ms = double_click_ms;
    return finish_first_click(state);
}

static uint8_t release_click(tg_button_state_t *state, uint64_t now)
{
    if (state->long_sent) {
        return 0;
    }
    if (state->held_ms >= state->long_ms) {
        return finish_first_click(state) | TG_BTN_LONG;
    }
    if (state->double_click_ms == 0) {
        state->short_held_ms = state->held_ms;
        return TG_BTN_SHORT;
    }
    if (state->second_pressed) {
        clear_click(state);
        return TG_BTN_DOUBLE;
    }
    state->waiting_second_click = true;
    state->first_release_since = now;
    state->first_held_ms = state->held_ms;
    return 0;
}

uint8_t tg_button_state_sample(tg_button_state_t *state, bool pressed, uint64_t now)
{
    uint8_t events = 0;
    if (pressed != state->candidate) {
        state->candidate = pressed;
        state->candidate_since = now;
    }
    if (state->waiting_second_click && !state->second_pressed &&
        now - state->first_release_since > state->double_click_ms) {
        events |= finish_first_click(state);
    }

    if (state->stable != state->candidate &&
        now - state->candidate_since >= state->debounce_ms) {
        state->stable = state->candidate;
        if (!state->armed) {
            if (!state->stable) {
                state->armed = true;
            }
            return 0;
        }
        if (state->stable) {
            state->pressed_since = state->candidate_since;
            state->held_ms = 0;
            state->long_sent = false;
            state->second_pressed = state->waiting_second_click;
            events |= TG_BTN_EDGE_PRESS;
        } else {
            state->held_ms = duration(state->candidate_since - state->pressed_since);
            events |= release_click(state, now) | TG_BTN_EDGE_RELEASE;
        }
    }
    /* A possible release must not turn a just-short-of-threshold press into a long press. */
    if (state->armed && state->stable && pressed && !state->long_sent &&
        now - state->pressed_since >= state->long_ms) {
        state->long_sent = true;
        state->held_ms = duration(now - state->pressed_since);
        events |= finish_first_click(state) | TG_BTN_LONG;
    }
    return events;
}
