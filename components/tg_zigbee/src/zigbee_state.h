#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    ZB_ROUTE_PROOFS = 16,
    ZB_ROUTE_PROOF_MS = 10000,
    ZB_ROUTE_CHANGES = 16,
    ZB_IDENTITY_QUERIES = 8,
    ZB_BIND_REQUESTS = 8,
    ZB_REQUEST_MS = 30000,
};

typedef enum {
    ZB_STATE_OK,
    ZB_STATE_UNKNOWN,
    ZB_STATE_CONFLICT,
    ZB_STATE_DUPLICATE,
    ZB_STATE_FULL,
    ZB_STATE_TOKEN_EXHAUSTED,
} zb_state_result_t;

typedef struct {
    uint64_t expires_at;
    uint16_t address;
    uint8_t ieee[8];
} zb_route_proof_t;

typedef struct {
    uint16_t address;
    uint8_t ieee[8];
    bool left;
} zb_route_change_t;

typedef struct {
    uint64_t expires_at;
    uint64_t route_epoch;
    uint32_t token;
    uint16_t address;
} zb_identity_query_t;

typedef struct {
    uint32_t request_id;
    uint16_t address;
    uint16_t cluster;
    uint8_t ieee[8];
    uint8_t endpoint;
} zb_bind_target_t;

typedef struct {
    uint64_t expires_at;
    uint32_t token;
    zb_bind_target_t target;
} zb_bind_request_t;

/* Zero initialized. Callers serialize access and pass monotonic milliseconds
 * with room for ZB_REQUEST_MS before UINT64_MAX. */
typedef struct {
    zb_route_proof_t routes[ZB_ROUTE_PROOFS];
    zb_route_change_t changes[ZB_ROUTE_CHANGES];
    zb_identity_query_t queries[ZB_IDENTITY_QUERIES];
    zb_bind_request_t binds[ZB_BIND_REQUESTS];
    uint64_t route_epoch;
    size_t next_route;
    uint32_t last_token;
} zb_state_t;

bool zb_valid_address(uint16_t address);
bool zb_valid_ieee(const uint8_t ieee[8]);
bool zb_valid_endpoint(uint8_t endpoint);

void zb_route_remember(zb_state_t *state, uint16_t address, const uint8_t ieee[8], uint64_t now);
void zb_route_leave(zb_state_t *state, uint16_t address, const uint8_t ieee[8]);
/* sdk_ieee is NULL when the SDK has no forward mapping. On success, the
 * caller also checks the SDK reverse mapping before using the result. */
zb_state_result_t zb_route_identity(const zb_state_t *state, uint16_t address,
                                   const uint8_t *sdk_ieee, uint64_t now, uint8_t ieee[8]);

/* Passing NULL as the snapshot to a take function cancels exactly that token. */
zb_state_result_t zb_query_begin(zb_state_t *state, uint16_t address, uint64_t now, uint32_t *token);
bool zb_query_take(zb_state_t *state, uint32_t token, uint64_t now, zb_identity_query_t *query);
/* query is the snapshot returned by zb_query_take. The caller validates the
 * ZDO status, echoed address and SDK mappings before accepting it. */
bool zb_query_accept(zb_state_t *state, const zb_identity_query_t *query,
                     const uint8_t ieee[8], uint64_t now);

zb_state_result_t zb_bind_begin(zb_state_t *state, const zb_bind_target_t *target,
                               uint64_t now, uint32_t *token);
bool zb_bind_take(zb_state_t *state, uint32_t token, uint64_t now, zb_bind_target_t *target);
