#include "zigbee_state.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t peer_a[8] = {0xa1, 0x11};
static const uint8_t peer_b[8] = {0xb2, 0x22};
static const uint8_t unknown[8] = {0};
static const uint8_t broadcast[8] = {255, 255, 255, 255, 255, 255, 255, 255};

static uint32_t begin_query(zb_state_t *state, uint16_t address, uint64_t now)
{
    uint32_t token = 0;
    assert(zb_query_begin(state, address, now, &token) == ZB_STATE_OK);
    assert(token != 0);
    return token;
}

static bool reply(zb_state_t *state, uint32_t token, const uint8_t ieee[8], uint64_t now)
{
    zb_identity_query_t query;
    assert(zb_query_take(state, token, now, &query));
    assert(!zb_query_take(state, token, now, NULL));
    return zb_query_accept(state, &query, ieee, now);
}

static void expect_identity(const zb_state_t *state, uint16_t address, uint64_t now,
                            const uint8_t expected[8])
{
    uint8_t ieee[8];
    assert(zb_route_identity(state, address, NULL, now, ieee) == ZB_STATE_OK);
    assert(memcmp(ieee, expected, sizeof(ieee)) == 0);
}

static void test_move_replaces_both_conflicting_proofs(void)
{
    zb_state_t state = {0};
    zb_route_remember(&state, 1, peer_a, 10);
    zb_route_remember(&state, 2, peer_b, 11);

    uint8_t ieee[8];
    assert(zb_route_identity(&state, 2, peer_a, 12, ieee) == ZB_STATE_CONFLICT);
    assert(zb_route_identity(&state, 3, peer_a, 12, ieee) == ZB_STATE_CONFLICT);
    assert(reply(&state, begin_query(&state, 2, 12), peer_a, 13));

    expect_identity(&state, 2, 14, peer_a);
    assert(zb_route_identity(&state, 1, NULL, 14, ieee) == ZB_STATE_UNKNOWN);
    assert(zb_route_identity(&state, 2, peer_b, 14, ieee) == ZB_STATE_CONFLICT);
    assert(zb_route_identity(&state, 3, broadcast, 14, ieee) == ZB_STATE_CONFLICT);
}

static void test_newer_route_changes(void)
{
    zb_state_t state = {0};
    uint32_t before_announce = begin_query(&state, 1, 0);
    zb_route_remember(&state, 2, peer_a, 1);
    assert(!reply(&state, before_announce, peer_a, 2));

    uint32_t before_reuse = begin_query(&state, 1, 3);
    zb_route_remember(&state, 1, peer_b, 4);
    assert(!reply(&state, before_reuse, peer_a, 5));
    expect_identity(&state, 1, 5, peer_b);

    uint32_t before_leave = begin_query(&state, 1, 6);
    zb_route_leave(&state, 1, peer_b);
    assert(!reply(&state, before_leave, peer_b, 7));
    uint8_t ieee[8];
    assert(zb_route_identity(&state, 1, NULL, 7, ieee) == ZB_STATE_UNKNOWN);
    assert(reply(&state, begin_query(&state, 1, 8), peer_b, 9));

    uint32_t before_matching_announce = begin_query(&state, 2, 10);
    zb_route_remember(&state, 2, peer_a, 11);
    assert(reply(&state, before_matching_announce, peer_a, 12));

    uint32_t old = begin_query(&state, 2, 13);
    assert(reply(&state, begin_query(&state, 3, 13), peer_a, 14));
    assert(!reply(&state, old, peer_a, 15));

    /* A delayed leave for the old short address must preserve the new proof. */
    zb_route_leave(&state, 2, peer_a);
    expect_identity(&state, 3, 15, peer_a);
    uint32_t before_ieee_only_leave = begin_query(&state, 3, 16);
    zb_route_leave(&state, 0xffff, peer_a);
    assert(!reply(&state, before_ieee_only_leave, peer_a, 17));
    assert(zb_route_identity(&state, 3, NULL, 17, ieee) == ZB_STATE_UNKNOWN);
}

static void test_history_and_eviction(void)
{
    zb_state_t state = {0};
    for (unsigned i = 1; i <= ZB_ROUTE_PROOFS; ++i) {
        uint8_t ieee[8] = {(uint8_t)i};
        zb_route_remember(&state, (uint16_t)i, ieee, 0);
    }
    assert(state.next_route == 0);
    const uint8_t first[8] = {1};
    zb_route_remember(&state, 1, first, 1);
    assert(state.next_route == 0);
    zb_route_remember(&state, 100, peer_a, 2);
    assert(state.next_route == 1);

    uint32_t old = begin_query(&state, 100, 3);
    zb_route_leave(&state, 100, peer_a);
    for (unsigned i = 0; i < ZB_ROUTE_CHANGES - 1; ++i) {
        zb_route_remember(&state, 101, peer_b, 4);
    }
    assert(!reply(&state, old, peer_a, 5));

    old = begin_query(&state, 103, 5);
    for (unsigned i = 0; i <= ZB_ROUTE_CHANGES; ++i) {
        zb_route_remember(&state, 101, peer_b, 6);
    }
    assert(!reply(&state, old, peer_a, 7));
    assert(reply(&state, begin_query(&state, 103, 7), peer_a, 8));

    size_t cursor = state.next_route;
    zb_route_remember(&state, 104, first, ZB_ROUTE_PROOF_MS + 9);
    assert(state.next_route == cursor);
}

static void test_query_expiry_and_capacity(void)
{
    zb_state_t state = {0};
    const uint64_t start = UINT32_MAX - 5;
    zb_route_remember(&state, 5, peer_a, start);
    uint32_t old = begin_query(&state, 1, start);
    for (unsigned i = 1; i < ZB_IDENTITY_QUERIES; ++i) {
        begin_query(&state, (uint16_t)(i + 1), start + 1);
    }
    uint32_t token;
    expect_identity(&state, 5, start + ZB_ROUTE_PROOF_MS - 1, peer_a);
    uint8_t ieee[8];
    assert(zb_route_identity(&state, 5, NULL, start + ZB_ROUTE_PROOF_MS, ieee) == ZB_STATE_UNKNOWN);
    assert(zb_query_begin(&state, 42, start + ZB_REQUEST_MS - 1, &token) == ZB_STATE_FULL);
    token = begin_query(&state, 42, start + ZB_REQUEST_MS);
    assert(token != old);
    assert(!zb_query_take(&state, old, start + ZB_REQUEST_MS, NULL));
    assert(!zb_query_take(&state, 0, start + ZB_REQUEST_MS, NULL));
    assert(!reply(&state, token, unknown, start + ZB_REQUEST_MS));
    assert(!reply(&state, begin_query(&state, 42, start + ZB_REQUEST_MS),
                  broadcast, start + ZB_REQUEST_MS));

    uint64_t later = start + UINT64_C(1) + UINT32_MAX;
    assert(zb_route_identity(&state, 5, NULL, later, ieee) == ZB_STATE_UNKNOWN);
    uint32_t untouched = begin_query(&state, 2, later);
    assert(!zb_query_take(&state, untouched, later + ZB_REQUEST_MS, NULL));
}

static void test_bind_tokens_and_capacity(void)
{
    zb_state_t state = {0};
    const uint64_t start = UINT32_MAX - 5;
    zb_bind_target_t request = {.request_id=1, .address=12, .cluster=6, .ieee={0xa1, 0x11}, .endpoint=3};
    uint32_t first, next;
    assert(zb_bind_begin(&state, &request, start, &first) == ZB_STATE_OK);
    assert(first != 0);
    assert(zb_bind_begin(&state, &request, start, &next) == ZB_STATE_DUPLICATE);

    zb_bind_target_t snapshot;
    assert(zb_bind_take(&state, first, start, &snapshot));
    assert(snapshot.request_id == request.request_id && snapshot.address == request.address);
    assert(snapshot.endpoint == request.endpoint && snapshot.cluster == request.cluster);
    assert(memcmp(snapshot.ieee, request.ieee, sizeof(snapshot.ieee)) == 0);

    assert(zb_bind_begin(&state, &request, start, &next) == ZB_STATE_OK);
    assert(!zb_bind_take(&state, first, start, NULL)); /* rollback after synchronous completion */
    assert(zb_bind_take(&state, next, start, NULL));   /* synchronous submission error */
    assert(!zb_bind_take(&state, next, start, &snapshot));
    assert(zb_bind_begin(&state, &request, start, &first) == ZB_STATE_OK);

    for (unsigned i = 1; i < ZB_BIND_REQUESTS; ++i) {
        request.request_id = i + 1;
        assert(zb_bind_begin(&state, &request, start + 1, &next) == ZB_STATE_OK);
    }
    request.request_id = ZB_BIND_REQUESTS + 1;
    assert(zb_bind_begin(&state, &request, start + ZB_REQUEST_MS - 1, &next) == ZB_STATE_FULL);

    request.request_id = 1;
    assert(zb_bind_begin(&state, &request, start + ZB_REQUEST_MS, &next) == ZB_STATE_OK);
    assert(!zb_bind_take(&state, first, start + ZB_REQUEST_MS, &snapshot));
    assert(zb_bind_take(&state, next, start + ZB_REQUEST_MS, &snapshot));
    assert(snapshot.request_id == 1);

    assert(zb_bind_begin(&state, &request, start + ZB_REQUEST_MS, &next) == ZB_STATE_OK);
    assert(!zb_bind_take(&state, next, start + 2 * ZB_REQUEST_MS, &snapshot));

    state.last_token = UINT32_MAX - 1;
    assert(zb_query_begin(&state, 1, start + 2 * ZB_REQUEST_MS, &next) == ZB_STATE_OK);
    assert(next == UINT32_MAX);
    assert(zb_bind_begin(&state, &request, start + 2 * ZB_REQUEST_MS,
                         &next) == ZB_STATE_TOKEN_EXHAUSTED);
    assert(zb_query_begin(&state, 1, start + 2 * ZB_REQUEST_MS,
                          &next) == ZB_STATE_TOKEN_EXHAUSTED);
}

int main(void)
{
    test_move_replaces_both_conflicting_proofs();
    test_newer_route_changes();
    test_history_and_eviction();
    test_query_expiry_and_capacity();
    test_bind_tokens_and_capacity();
    puts("zigbee_state_test: PASS");
    return 0;
}
