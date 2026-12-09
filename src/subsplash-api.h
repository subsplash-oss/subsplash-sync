#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <time.h>
#include <pthread.h>

#define SUBSPLASH_MAX_URL 512
#define SUBSPLASH_MAX_TOKEN 4096
#define SUBSPLASH_MAX_FIELD 256
#define SUBSPLASH_MAX_ID 64

typedef struct {
	char base_url[SUBSPLASH_MAX_URL];
	char client_id[SUBSPLASH_MAX_FIELD];
	char client_secret[SUBSPLASH_MAX_FIELD];
	char app_key[8];
	char access_token[SUBSPLASH_MAX_TOKEN];
	time_t token_expiry;
	/* Guards the strings above, token_expiry, sync_enabled, and settings_gen. */
	pthread_mutex_t token_lock;
	/* Bumped when the settings change, so a token for older settings is not cached. */
	unsigned long settings_gen;
	bool initialized;
	/* True only while the scheduler is running. Test Connection leaves this false. */
	bool sync_enabled;
	/* Set asynchronously to abort an in-flight request (e.g. on shutdown)
	 * so the joining thread never blocks on a hung network call. */
	int abort_requested;
} subsplash_client_t;

typedef struct {
	char id[SUBSPLASH_MAX_ID];
	char start_at[32];
	char end_at[32];
	char status[24];
	time_t start_epoch;
	time_t end_epoch;
	bool simulated_live;
	bool valid;
} subsplash_broadcast_t;

/* Fetch result codes returned alongside the broadcast struct. */
#define SUBSPLASH_FETCH_OK         0
#define SUBSPLASH_FETCH_API_ERROR  1
#define SUBSPLASH_FETCH_NO_DATA    2
#define SUBSPLASH_FETCH_AUTH_ERROR 3
#define SUBSPLASH_FETCH_NOT_FOUND  4

/*
 * Set up a client and its lock. Call it only when no other thread uses the
 * client. Use subsplash_client_update() for a client that is in use.
 */
bool subsplash_client_init(subsplash_client_t *client, const char *base_url, const char *client_id,
			   const char *client_secret, const char *app_key, bool sync_enabled);

/*
 * Replace the settings of an initialized client under its lock. Safe while
 * another thread runs requests. A changed setting discards the cached token,
 * so the next request authenticates again. sync_enabled and an abort request
 * keep their values.
 */
bool subsplash_client_update(subsplash_client_t *client, const char *base_url, const char *client_id,
			     const char *client_secret, const char *app_key);

void subsplash_client_destroy(subsplash_client_t *client);

/* Marks later requests from this client as an enabled Sync scheduler. */
void subsplash_client_set_sync_enabled(subsplash_client_t *client, bool enabled);

/*
 * Request that any in-flight request abort as soon as possible. Safe to call
 * from another thread; the request returns with an error shortly after.
 */
void subsplash_client_abort(subsplash_client_t *client);

bool subsplash_client_authenticate(subsplash_client_t *client);

/*
 * Fetch the earliest non-terminal upcoming broadcast. Skips
 * ended/on-demand/never-happened results. Returns a
 * SUBSPLASH_FETCH_* result code.
 */
int subsplash_client_fetch_broadcasts(subsplash_client_t *client, subsplash_broadcast_t *out);

/*
 * Fetch a single broadcast by ID. Used as a defensive fallback when the
 * tracked broadcast drops from list results.
 */
int subsplash_client_fetch_by_id(subsplash_client_t *client, const char *id, subsplash_broadcast_t *out);

bool subsplash_client_test_connection(subsplash_client_t *client, char *status_out, size_t status_len);

#ifdef __cplusplus
}
#endif
