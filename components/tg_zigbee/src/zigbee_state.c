#include "zigbee_state.h"
#include <string.h>

bool zb_valid_address(uint16_t address)
{
    return address > 0 && address < 0xfff8;
}

bool zb_valid_ieee(const uint8_t ieee[8])
{
    static const uint8_t unknown[8] = {0};
    static const uint8_t broadcast[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return memcmp(ieee, unknown, 8) != 0 && memcmp(ieee, broadcast, 8) != 0;
}

bool zb_valid_endpoint(uint8_t endpoint)
{
    return endpoint > 0 && endpoint <= 240;
}

static bool live_proof(const zb_route_proof_t *proof, uint64_t now)
{
    return proof->address && now < proof->expires_at;
}

static void record_change(zb_state_t *state, uint16_t address, const uint8_t ieee[8], bool left)
{
    zb_route_change_t *change = &state->changes[state->route_epoch % ZB_ROUTE_CHANGES];
    *change = (zb_route_change_t){.address = address, .left = left};
    memcpy(change->ieee, ieee, sizeof(change->ieee));
    ++state->route_epoch;
}

void zb_route_remember(zb_state_t *state, uint16_t address, const uint8_t ieee[8], uint64_t now)
{
    if (!zb_valid_address(address) || !zb_valid_ieee(ieee)) return;

    zb_route_proof_t *slot = NULL;
    zb_route_proof_t *available = NULL;
    for (size_t i = 0; i < ZB_ROUTE_PROOFS; ++i) {
        zb_route_proof_t *proof = &state->routes[i];
        if (!available && !live_proof(proof, now)) available = proof;
        if (!proof->address) continue;
        bool same_address = proof->address == address;
        bool same_ieee = memcmp(proof->ieee, ieee, sizeof(proof->ieee)) == 0;
        if (same_address || same_ieee) {
            if (!slot || (same_address && same_ieee)) slot = proof;
            proof->address = 0;
        }
    }
    if (!slot) slot = available;
    if (!slot) {
        slot = &state->routes[state->next_route];
        state->next_route = (state->next_route + 1) % ZB_ROUTE_PROOFS;
    }
    *slot = (zb_route_proof_t){.expires_at = now + ZB_ROUTE_PROOF_MS, .address = address};
    memcpy(slot->ieee, ieee, sizeof(slot->ieee));
    record_change(state, address, ieee, false);
}

void zb_route_leave(zb_state_t *state, uint16_t address, const uint8_t ieee[8])
{
    bool has_address = zb_valid_address(address);
    bool has_ieee = zb_valid_ieee(ieee);
    if (!has_address && !has_ieee) return;

    for (size_t i = 0; i < ZB_ROUTE_PROOFS; ++i) {
        zb_route_proof_t *proof = &state->routes[i];
        if (proof->address && (!has_address || proof->address == address) &&
            (!has_ieee || memcmp(proof->ieee, ieee, sizeof(proof->ieee)) == 0)) {
            proof->address = 0;
        }
    }
    record_change(state, address, ieee, true);
}

zb_state_result_t zb_route_identity(const zb_state_t *state, uint16_t address,
                                   const uint8_t *sdk_ieee, uint64_t now, uint8_t ieee[8])
{
    if (!zb_valid_address(address)) return ZB_STATE_UNKNOWN;
    if (sdk_ieee && !zb_valid_ieee(sdk_ieee)) return ZB_STATE_CONFLICT;

    const uint8_t *candidate = sdk_ieee;
    for (size_t i = 0; i < ZB_ROUTE_PROOFS; ++i) {
        const zb_route_proof_t *proof = &state->routes[i];
        if (!live_proof(proof, now)) continue;
        if (proof->address == address) {
            if (sdk_ieee && memcmp(sdk_ieee, proof->ieee, sizeof(proof->ieee))) {
                return ZB_STATE_CONFLICT;
            }
            candidate = proof->ieee;
        } else if (sdk_ieee && !memcmp(sdk_ieee, proof->ieee, sizeof(proof->ieee))) {
            return ZB_STATE_CONFLICT;
        }
    }
    if (!candidate) return ZB_STATE_UNKNOWN;
    memcpy(ieee, candidate, 8);
    return ZB_STATE_OK;
}

static zb_state_result_t next_token(zb_state_t *state, uint32_t *token)
{
    /* The SDK can retain old contexts after local expiry. Never recycle one. */
    if (state->last_token == UINT32_MAX) return ZB_STATE_TOKEN_EXHAUSTED;
    *token = ++state->last_token;
    return ZB_STATE_OK;
}

zb_state_result_t zb_query_begin(zb_state_t *state, uint16_t address, uint64_t now, uint32_t *token)
{
    for (size_t i = 0; i < ZB_IDENTITY_QUERIES; ++i) {
        zb_identity_query_t *slot = &state->queries[i];
        if (slot->token && now < slot->expires_at) continue;
        zb_state_result_t result = next_token(state, token);
        if (result != ZB_STATE_OK) return result;
        *slot = (zb_identity_query_t){.expires_at = now + ZB_REQUEST_MS,
            .route_epoch = state->route_epoch, .token = *token, .address = address};
        return ZB_STATE_OK;
    }
    return ZB_STATE_FULL;
}

bool zb_query_take(zb_state_t *state, uint32_t token, uint64_t now, zb_identity_query_t *query)
{
    if (!token) return false;
    for (size_t i = 0; i < ZB_IDENTITY_QUERIES; ++i) {
        zb_identity_query_t *slot = &state->queries[i];
        if (slot->token != token) continue;
        bool live = now < slot->expires_at;
        if (live && query) *query = *slot;
        slot->token = 0;
        return live;
    }
    return false;
}

bool zb_query_accept(zb_state_t *state, const zb_identity_query_t *query,
                     const uint8_t ieee[8], uint64_t now)
{
    if (!zb_valid_ieee(ieee) || now >= query->expires_at) return false;

    /* Leave and displaced proofs must remain visible to requests already in
     * flight. If the bounded history wrapped, freshness cannot be established. */
    if (state->route_epoch - query->route_epoch > ZB_ROUTE_CHANGES) return false;
    for (uint64_t epoch = query->route_epoch; epoch < state->route_epoch; ++epoch) {
        const zb_route_change_t *change = &state->changes[epoch % ZB_ROUTE_CHANGES];
        bool same_address = change->address == query->address;
        bool same_ieee = memcmp(change->ieee, ieee, sizeof(change->ieee)) == 0;
        if ((same_address || same_ieee) && (change->left || !same_address || !same_ieee)) {
            return false;
        }
    }
    zb_route_remember(state, query->address, ieee, now);
    return true;
}

zb_state_result_t zb_bind_begin(zb_state_t *state, const zb_bind_target_t *target,
                               uint64_t now, uint32_t *token)
{
    zb_bind_request_t *slot = NULL;
    for (size_t i = 0; i < ZB_BIND_REQUESTS; ++i) {
        zb_bind_request_t *candidate = &state->binds[i];
        if (candidate->token && now < candidate->expires_at) {
            if (candidate->target.request_id == target->request_id) return ZB_STATE_DUPLICATE;
        } else if (!slot) {
            slot = candidate;
        }
    }
    if (!slot) return ZB_STATE_FULL;
    zb_state_result_t result = next_token(state, token);
    if (result != ZB_STATE_OK) return result;
    *slot = (zb_bind_request_t){.expires_at = now + ZB_REQUEST_MS, .token = *token, .target = *target};
    return ZB_STATE_OK;
}

bool zb_bind_take(zb_state_t *state, uint32_t token, uint64_t now, zb_bind_target_t *target)
{
    if (!token) return false;
    for (size_t i = 0; i < ZB_BIND_REQUESTS; ++i) {
        zb_bind_request_t *slot = &state->binds[i];
        if (slot->token != token) continue;
        bool live = now < slot->expires_at;
        if (live && target) *target = slot->target;
        slot->token = 0;
        return live;
    }
    return false;
}
