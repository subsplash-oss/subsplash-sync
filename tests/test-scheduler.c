/*
 * Unit tests for scheduler.c
 *
 * Static functions are accessed by #include-ing the source file
 * directly.  The subsplash API functions called by the scheduler
 * are replaced with controllable mocks defined below.
 */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>
#include <time.h>

/* Pull in headers for types before defining mocks. */
#include "subsplash-api.h"
#include "scheduler.h"

/* ------------------------------------------------------------------ */
/* Mock API layer                                                     */
/* ------------------------------------------------------------------ */

static int mock_fetch_result;
static subsplash_broadcast_t mock_broadcast;
static int mock_by_id_result;
static subsplash_broadcast_t mock_by_id_broadcast;

static bool mock_sync_enabled;
static int mock_init_calls;
static int mock_update_calls;

bool subsplash_client_init(subsplash_client_t *client, const char *base_url, const char *client_id,
			   const char *client_secret, const char *app_key, bool sync_enabled)
{
	client->initialized = true;
	mock_init_calls++;
	(void)base_url;
	(void)client_id;
	(void)client_secret;
	(void)app_key;
	mock_sync_enabled = sync_enabled;
	return true;
}

bool subsplash_client_update(subsplash_client_t *client, const char *base_url, const char *client_id,
			     const char *client_secret, const char *app_key)
{
	(void)client;
	(void)base_url;
	(void)client_id;
	(void)client_secret;
	(void)app_key;
	mock_update_calls++;
	return true;
}

void subsplash_client_destroy(subsplash_client_t *client)
{
	client->initialized = false;
}

void subsplash_client_abort(subsplash_client_t *client)
{
	(void)client;
}

void subsplash_client_set_sync_enabled(subsplash_client_t *client, bool enabled)
{
	(void)client;
	mock_sync_enabled = enabled;
}

int subsplash_client_fetch_broadcasts(subsplash_client_t *client, subsplash_broadcast_t *out)
{
	(void)client;
	if (out)
		*out = mock_broadcast;
	return mock_fetch_result;
}

int subsplash_client_fetch_by_id(subsplash_client_t *client, const char *id, subsplash_broadcast_t *out)
{
	(void)client;
	(void)id;
	if (out)
		*out = mock_by_id_broadcast;
	return mock_by_id_result;
}

/*
 * Include scheduler.c to gain access to its static functions.
 * Headers already included above are skipped via #pragma once.
 */
#include "scheduler.c"

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static void reset_mocks(void)
{
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_by_id_broadcast, 0, sizeof(mock_by_id_broadcast));
	mock_init_calls = 0;
	mock_update_calls = 0;
}

static void init_test_scheduler(scheduler_t *s)
{
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->stop_mutex, NULL);
	pthread_cond_init(&s->stop_cond, NULL);
	sched_atomic_store(&s->start_lead_minutes, SCHED_DEFAULT_START_LEAD_MINUTES);
	sched_atomic_store(&s->stop_lag_minutes, SCHED_DEFAULT_STOP_LAG_MINUTES);
	s->cached_start_epoch = 0;
	s->cached_end_epoch = 0;
}

static void destroy_test_scheduler(scheduler_t *s)
{
	pthread_mutex_destroy(&s->lock);
	pthread_mutex_destroy(&s->stop_mutex);
	pthread_cond_destroy(&s->stop_cond);
}

static void make_broadcast(subsplash_broadcast_t *b, const char *id, const char *status, time_t start, time_t end,
			   bool simulated_live)
{
	memset(b, 0, sizeof(*b));
	snprintf(b->id, sizeof(b->id), "%s", id);
	snprintf(b->status, sizeof(b->status), "%s", status);
	b->start_epoch = start;
	b->end_epoch = end;
	b->simulated_live = simulated_live;
	b->valid = true;
	snprintf(b->start_at, sizeof(b->start_at), "start");
	snprintf(b->end_at, sizeof(b->end_at), "end");
}

/* ================================================================== */
/* compute_backoff_sec tests                                          */
/* ================================================================== */

static void test_backoff_zero_failures(void **state)
{
	(void)state;
	assert_int_equal(compute_backoff_sec(0), 0);
}

static void test_backoff_negative_failures(void **state)
{
	(void)state;
	assert_int_equal(compute_backoff_sec(-1), 0);
}

static void test_backoff_one_failure(void **state)
{
	(void)state;
	/* base_delay = 2, jitter in [1, 2]. */
	for (int i = 0; i < 50; i++) {
		int val = compute_backoff_sec(1);
		assert_in_range(val, 1, SCHED_BACKOFF_INITIAL_SEC);
	}
}

static void test_backoff_two_failures(void **state)
{
	(void)state;
	/* base_delay = 4, jitter in [2, 4]. */
	for (int i = 0; i < 50; i++) {
		int val = compute_backoff_sec(2);
		assert_in_range(val, 2, 4);
	}
}

static void test_backoff_cap(void **state)
{
	(void)state;
	for (int i = 0; i < 50; i++) {
		int val = compute_backoff_sec(100);
		assert_in_range(val, SCHED_BACKOFF_MAX_SEC / 2, SCHED_BACKOFF_MAX_SEC);
	}
}

/* ================================================================== */
/* check_cached_stop tests                                            */
/* ================================================================== */

static void test_cached_stop_no_cache(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.cached_end_epoch = 0;

	check_cached_stop(&s, time(NULL) + 9999);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_cached_stop_before_trigger(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.cached_end_epoch = time(NULL) + 600;

	check_cached_stop(&s, time(NULL));
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_cached_stop_at_trigger(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.cached_end_epoch = 1000;
	snprintf(s.acted_broadcast_id, sizeof(s.acted_broadcast_id), "bc-1");

	/* trigger_stop = 1000 + 120 = 1120. */
	check_cached_stop(&s, 1120);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_true(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_cached_stop_already_stopped(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	sched_atomic_store(&s.stop_lag_minutes, 0);
	s.cached_end_epoch = 100;
	s.acted_stopped = true;

	check_cached_stop(&s, 9999);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* scheduler_poll_once tests                                          */
/* ================================================================== */

static void test_poll_api_error(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;

	scheduler_poll_once(&s);
	assert_int_equal(s.consecutive_failures, 1);

	scheduler_poll_once(&s);
	assert_int_equal(s.consecutive_failures, 2);

	destroy_test_scheduler(&s);
}

static void test_poll_no_data(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;

	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "No upcoming broadcasts");

	destroy_test_scheduler(&s);
}

static void test_poll_start_in_window(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-100", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_int_equal(s.consecutive_failures, 0);

	destroy_test_scheduler(&s);
}

static void test_poll_before_start_window(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	/* start_lead = 2 min, start is 5 min away. */
	make_broadcast(&mock_broadcast, "bc-101", "scheduled", now + 300, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_started);

	destroy_test_scheduler(&s);
}

static void test_poll_stop_past_end(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	/* Broadcast already ended, end + lag has passed. */
	make_broadcast(&mock_broadcast, "bc-200", "scheduled", now - 7200, now - 600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	/*
	 * First poll: broadcast is past end, also past start window
	 * so both START and STOP fire.  STOP overwrites START in the
	 * action field.
	 */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_true(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_poll_transition_far_future_stops(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* First broadcast: started but not stopped. */
	make_broadcast(&mock_broadcast, "bc-300", "live", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/*
	 * The live broadcast ended and dropped from results; the only
	 * remaining broadcast is scheduled far in the future, well
	 * outside its start window.  The ended broadcast must be
	 * STOPped, not RESTARTed into the future event.
	 */
	make_broadcast(&mock_broadcast, "bc-301", "scheduled", now + 600, now + 7200, false);

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	/* The future broadcast is now tracked for its eventual start. */
	assert_string_equal(s.acted_broadcast_id, "bc-301");
	assert_false(s.acted_started);

	destroy_test_scheduler(&s);
}

static void test_poll_broadcast_transition_in_start_window(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* First broadcast: started, streaming. */
	make_broadcast(&mock_broadcast, "bc-310", "live", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/*
	 * Second broadcast starts soon -- within the start_lead
	 * window.  The START must not overwrite the TRANSITION in the
	 * same poll cycle.
	 */
	make_broadcast(&mock_broadcast, "bc-311", "scheduled", now + 30, now + 7200, false);

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);

	/*
	 * Next poll: TRANSITION was consumed, now the scheduler should
	 * signal START for the new broadcast.
	 */
	s.action = SCHED_ACTION_NONE;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);

	destroy_test_scheduler(&s);
}

static void test_poll_simulated_live_skip(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-400", "scheduled", now + 60, now + 3600, true);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	/* acted_started is still set -- the scheduler tracks it. */
	assert_true(s.acted_started);
	/*
	 * A simulated-live broadcast is marked fully handled (acted_stopped)
	 * so a later broadcast transition cannot signal a spurious RESTART.
	 */
	assert_true(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_poll_simulated_then_transition_no_restart(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/*
	 * Simulated-live broadcast in its start window: tracked and marked
	 * handled, but OBS is never started.
	 */
	make_broadcast(&mock_broadcast, "bc-410", "live", now - 60, now + 3600, true);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_true(s.acted_started);
	assert_true(s.acted_stopped);

	/*
	 * The simulated broadcast ends and a different broadcast appears.
	 * Because nothing was ever streamed, the transition must NOT signal
	 * RESTART (which would start OBS). The new broadcast is far in the
	 * future, so no START fires either.
	 */
	make_broadcast(&mock_broadcast, "bc-411", "scheduled", now + 600, now + 7200, false);
	scheduler_poll_once(&s);
	assert_int_not_equal(s.action, SCHED_ACTION_RESTART);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_string_equal(s.acted_broadcast_id, "bc-411");

	destroy_test_scheduler(&s);
}

static void test_poll_terminal_status_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* Simulate a broadcast that was started, then ended early. */
	make_broadcast(&mock_broadcast, "bc-500", "live", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/* Broadcast transitions to "ended". */
	make_broadcast(&mock_broadcast, "bc-500", "ended", now - 3600, now + 3600, false);

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_true(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_poll_no_data_fallback_by_id(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* First poll picks up a broadcast and starts. */
	make_broadcast(&mock_broadcast, "bc-600", "live", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/*
	 * Next poll returns no data, but the by-id fallback finds
	 * the broadcast in terminal state.
	 */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));

	make_broadcast(&mock_by_id_broadcast, "bc-600", "ended", now - 3600, now + 3600, false);
	mock_by_id_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);

	destroy_test_scheduler(&s);
}

static void test_poll_deleted_broadcast_stops(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* First poll picks up a broadcast and starts. */
	make_broadcast(&mock_broadcast, "bc-700", "live", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/*
	 * Broadcast is deleted: it drops from list results and the
	 * by-id fallback returns NOT_FOUND (HTTP 404). The scheduler
	 * must STOP promptly rather than wait out the cached end time.
	 */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_true(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_poll_deleted_broadcast_not_started_no_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/*
	 * Track a broadcast scheduled in the future, outside its start
	 * window, so it is tracked but never started.
	 */
	make_broadcast(&mock_broadcast, "bc-701", "scheduled", now + 600, now + 7200, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_string_equal(s.acted_broadcast_id, "bc-701");
	assert_false(s.acted_started);

	/*
	 * The future broadcast is deleted before it ever started. With
	 * nothing streaming, a 404 must not signal a spurious STOP.
	 */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_stopped);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* compute_poll_interval tests                                        */
/* ================================================================== */

static void test_poll_interval_no_cached_event(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, SCHED_POLL_IDLE_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_event_far_away(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* Event 2 hours from now => secs_to_event ~7080 => 7080/10 = 708,
	 * capped at 300. Jitter adds 0-25% on top: 300-375. */
	s.cached_start_epoch = time(NULL) + 7200;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= SCHED_POLL_IDLE_SEC && interval <= SCHED_POLL_IDLE_SEC * 5 / 4);

	destroy_test_scheduler(&s);
}

static void test_scheduler_marks_sync_enabled_only_while_running(void **state)
{
	(void)state;
	scheduler_t s;

	reset_mocks();
	init_test_scheduler(&s);
	scheduler_configure(&s, "https://example.com", "id", "secret", "APPKEY1", 2, 2);
	assert_false(mock_sync_enabled);

	assert_true(scheduler_start(&s));
	assert_true(mock_sync_enabled);

	scheduler_configure(&s, "https://example.com", "id", "secret", "APPKEY1", 2, 2);
	assert_true(mock_sync_enabled);

	scheduler_stop(&s);
	assert_false(mock_sync_enabled);
	destroy_test_scheduler(&s);
}

static void test_configure_while_running_updates_client_in_place(void **state)
{
	(void)state;
	scheduler_t s;

	reset_mocks();
	init_test_scheduler(&s);
	scheduler_configure(&s, "https://example.com", "id", "secret", "APPKEY1", 2, 2);
	assert_int_equal(mock_init_calls, 1);

	assert_true(scheduler_start(&s));
	scheduler_configure(&s, "https://example.com", "id2", "secret2", "APPKEY2", 1, 3);
	assert_int_equal(mock_init_calls, 1);
	assert_int_equal(mock_update_calls, 1);
	assert_true(mock_sync_enabled);

	scheduler_stop(&s);
	assert_false(s.api.initialized);

	/* After a stop no thread uses the client, so Enable sets it up again. */
	scheduler_configure(&s, "https://example.com", "id2", "secret2", "APPKEY2", 1, 3);
	assert_int_equal(mock_init_calls, 2);
	assert_int_equal(mock_update_calls, 1);
	destroy_test_scheduler(&s);
}

static void test_poll_interval_event_proportional(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* Event 10 minutes from now, lead 2 min => trigger in 8 min (480s).
	 * 480/10 = 48. Jitter adds 0-25%: 48-60. */
	s.cached_start_epoch = time(NULL) + 600;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 40 && interval <= 65);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_event_imminent(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* Event 2 min 20s from now, lead 2 min, offset 10s => 30s to
	 * trigger. 30/10 = 3, clamped up to 30. Jitter could push it above
	 * 30, but the exact-clamp (secs_to_event=30) caps it back. */
	s.cached_start_epoch = time(NULL) + 140;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 29 && interval <= SCHED_POLL_MIN_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_event_past_trigger(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* Event already within start_lead (past the trigger point). */
	s.cached_start_epoch = time(NULL) + 60;

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, SCHED_POLL_MIN_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_clamp_to_exact(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	sched_atomic_store(&s.start_lead_minutes, 0);

	/* Event 15s away with no lead and the 10s offset => secs_to_event
	 * = 25. 25/10 = 2 => clamped to 30. But secs_to_event (25) <
	 * interval (30), so exact-clamp fires: interval = 25. */
	s.cached_start_epoch = time(NULL) + 15;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 23 && interval <= 27);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_pending_stop_after_list_drop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/*
	 * Broadcast ended and dropped from the upcoming list, so
	 * cached_start_epoch was cleared to 0. A stop is still pending
	 * (started, not stopped) with stop lag = 2 min and the end 30s ago,
	 * so the stop trigger is ~90s out. Without the fix the interval would
	 * idle at 300s and the stop would fire ~5 min late; it must instead
	 * clamp to the ~90s remaining until end + lag.
	 */
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.acted_started = true;
	s.acted_stopped = false;
	s.cached_start_epoch = 0;
	s.cached_end_epoch = time(NULL) - 30;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 85 && interval <= 95);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_pending_stop_clamps_start_interval(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/*
	 * Broadcast still listed and live: cached_start_epoch is set and the
	 * start trigger has passed, so the start-based interval would be the
	 * 30s minimum. The stop trigger is only 10s out, so the pending-stop
	 * clamp must pull the interval down to ~10s so the loop wakes exactly
	 * at end + lag.
	 */
	sched_atomic_store(&s.stop_lag_minutes, 0);
	s.acted_started = true;
	s.acted_stopped = false;
	s.cached_start_epoch = time(NULL) - 3600;
	s.cached_end_epoch = time(NULL) + 10;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 8 && interval <= 12);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_pending_stop_past_due(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/*
	 * Stop trigger already passed (e.g. the machine was suspended) with
	 * the broadcast dropped from the list. The interval must not idle at
	 * 300s; it should poll promptly (<= 30s) to fire the pending stop.
	 */
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.acted_started = true;
	s.acted_stopped = false;
	s.cached_start_epoch = 0;
	s.cached_end_epoch = time(NULL) - 600;

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, SCHED_POLL_MIN_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_not_started_ignores_end(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/*
	 * A cached end time with nothing streaming (not started) must not
	 * influence the interval -- only pending stops matter. With no start
	 * cached, the interval stays idle.
	 */
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.acted_started = false;
	s.acted_stopped = false;
	s.cached_start_epoch = 0;
	s.cached_end_epoch = time(NULL) + 10;

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, SCHED_POLL_IDLE_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_already_stopped_ignores_end(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/*
	 * Once the stop has already fired, a cached end must not keep the
	 * loop polling tightly -- it returns to the idle interval.
	 */
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.acted_started = true;
	s.acted_stopped = true;
	s.cached_start_epoch = 0;
	s.cached_end_epoch = time(NULL) + 10;

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, SCHED_POLL_IDLE_SEC);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* Start offset tests                                                 */
/* ================================================================== */

static void test_start_offset_delays_trigger(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	/* start_lead 2 min, offset 10s: the trigger is start - 110s. With
	 * start 120s out the trigger is 10s away, so no START yet. Without
	 * the offset the trigger would be now and START would fire. */
	make_broadcast(&mock_broadcast, "bc-o1", "scheduled", now + 120, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_started);

	destroy_test_scheduler(&s);
}

static void test_start_offset_fires_at_trigger(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	/* The trigger is start - 110s. With start 100s out it has passed. */
	make_broadcast(&mock_broadcast, "bc-o2", "scheduled", now + 100, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* Watchdog tests                                                     */
/* ================================================================== */

static void test_watchdog_arms_on_start(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_int_equal(s.watchdog_restarts, 0);
	/* Deadline is max(now, start) + 90; start is in the future. */
	assert_true(s.watchdog_deadline >= now + 60 + SCHED_WATCHDOG_SEC - 2);
	assert_true(s.watchdog_deadline <= now + 60 + SCHED_WATCHDOG_SEC + 2);

	destroy_test_scheduler(&s);
}

static void test_watchdog_deadline_uses_now_when_start_passed(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	/* Start already passed but the broadcast is still scheduled and
	 * before its end, so START fires now and the deadline is now + 90. */
	make_broadcast(&mock_broadcast, "bc-w9", "scheduled", now - 30, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.watchdog_deadline >= now + SCHED_WATCHDOG_SEC - 2);
	assert_true(s.watchdog_deadline <= now + SCHED_WATCHDOG_SEC + 2);

	destroy_test_scheduler(&s);
}

static void test_watchdog_restarts_when_not_live(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w2", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	s.action = SCHED_ACTION_NONE;

	/* Force the deadline into the past and poll again. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	assert_int_equal(s.watchdog_restarts, 1);
	/* The next deadline is restart time + restart delay + watchdog. */
	assert_true(s.watchdog_deadline >= time(NULL) + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC - 2);

	destroy_test_scheduler(&s);
}

static void test_watchdog_caps_at_three_restarts(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w3", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	for (int i = 0; i < SCHED_WATCHDOG_MAX_RESTARTS; i++) {
		s.watchdog_deadline = time(NULL) - 1;
		scheduler_poll_once(&s);
		assert_int_equal(s.action, SCHED_ACTION_RESTART);
		assert_int_equal(s.watchdog_restarts, i + 1);
		s.action = SCHED_ACTION_NONE;
	}

	/* At the cap the next deadline reports the failure instead. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_string_equal(s.status_text, "Stream did not go live");
	assert_int_equal(s.watchdog_deadline, 0);

	destroy_test_scheduler(&s);
}

static void test_watchdog_disarms_when_live(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w4", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.watchdog_deadline > 0);
	s.action = SCHED_ACTION_NONE;

	/* The broadcast reaches live before the deadline. */
	make_broadcast(&mock_broadcast, "bc-w4", "live", now + 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_true(s.broadcast_live);

	destroy_test_scheduler(&s);
}

static void test_watchdog_give_up_status_persists(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w10", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	/* Drive the watchdog to the cap, then past the last deadline. */
	for (int i = 0; i < SCHED_WATCHDOG_MAX_RESTARTS; i++) {
		s.watchdog_deadline = time(NULL) - 1;
		scheduler_poll_once(&s);
		s.action = SCHED_ACTION_NONE;
	}
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "Stream did not go live");
	assert_true(s.watchdog_gave_up);

	/* The next poll must keep the failure status, not "Monitoring". */
	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "Stream did not go live");
	assert_true(strstr(s.last_activity, "Stream did not go live") != NULL);

	/* A live broadcast clears the failure status. */
	make_broadcast(&mock_broadcast, "bc-w10", "live", now + 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_false(s.watchdog_gave_up);
	assert_string_equal(s.status_text, "Monitoring");

	destroy_test_scheduler(&s);
}

static void test_watchdog_give_up_clears_on_new_broadcast(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w11", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	for (int i = 0; i < SCHED_WATCHDOG_MAX_RESTARTS; i++) {
		s.watchdog_deadline = time(NULL) - 1;
		scheduler_poll_once(&s);
		s.action = SCHED_ACTION_NONE;
	}
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_true(s.watchdog_gave_up);

	/* A new broadcast id resets the failure status. */
	make_broadcast(&mock_broadcast, "bc-w12", "scheduled", now + 600, now + 7200, false);
	scheduler_poll_once(&s);
	assert_false(s.watchdog_gave_up);
	assert_string_equal(s.acted_broadcast_id, "bc-w12");

	destroy_test_scheduler(&s);
}

static void test_watchdog_resets_on_new_broadcast(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w5", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	/* One restart, then a new broadcast id appears. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.watchdog_restarts, 1);
	s.action = SCHED_ACTION_NONE;

	make_broadcast(&mock_broadcast, "bc-w6", "scheduled", now + 600, now + 7200, false);
	scheduler_poll_once(&s);
	assert_string_equal(s.acted_broadcast_id, "bc-w6");
	assert_int_equal(s.watchdog_restarts, 0);
	assert_int_equal(s.watchdog_deadline, 0);

	destroy_test_scheduler(&s);
}

static void test_watchdog_skips_simulated(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w7", "scheduled", now + 60, now + 3600, true);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(s.watchdog_deadline, 0);

	destroy_test_scheduler(&s);
}

static void test_watchdog_skips_after_user_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-w8", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	/* A user stop disables the watchdog. */
	sched_atomic_store(&s.user_stop_event, 1);
	scheduler_poll_once(&s);
	assert_true(s.user_stopped);
	assert_true(s.acted_stopped);
	assert_int_equal(s.watchdog_deadline, 0);

	/* Even a past deadline must not restart. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* Output retry tests                                                 */
/* ================================================================== */

static void test_last_event_survives_monitoring_poll(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-le1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "Monitoring");
	assert_true(strstr(s.last_activity, "Monitoring") != NULL);
	s.action = SCHED_ACTION_NONE;

	/* A watchdog restart sets Last Event. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	s.action = SCHED_ACTION_NONE;

	/* A routine poll updates the status line but keeps Last Event. */
	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "Monitoring");
	assert_true(strstr(s.last_activity, "Restarting") != NULL);

	/* An output failure replaces Last Event, and it also survives. */
	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	scheduler_poll_once(&s);
	assert_string_equal(s.status_text, "Monitoring");
	assert_true(strstr(s.last_activity, "Output failed") != NULL);

	destroy_test_scheduler(&s);
}

static void test_output_retry_delay_backs_off(void **state)
{
	(void)state;
	assert_int_equal(compute_output_retry_delay(0), 20);
	assert_int_equal(compute_output_retry_delay(1), 40);
	assert_int_equal(compute_output_retry_delay(2), 80);
	assert_int_equal(compute_output_retry_delay(3), 120);
	assert_int_equal(compute_output_retry_delay(10), 120);
}

static void test_output_retry_backoff_resets_when_live(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-rb1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	/* Two failures: the second waits 40s. */
	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	assert_int_equal(s.output_retry_count, 2);
	assert_true(s.output_retry_at >= time(NULL) + 40 - 2);
	assert_true(strstr(s.last_activity, "retrying in 40s (turn off Sync to cancel)") != NULL);

	/* Going live resets the backoff. */
	make_broadcast(&mock_broadcast, "bc-rb1", "live", now + 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.output_retry_count, 0);

	destroy_test_scheduler(&s);
}

static void test_output_failure_schedules_retry(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-r1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	assert_true(s.output_retry_pending);
	assert_true(s.output_retry_at >= time(NULL) + SCHED_OUTPUT_RETRY_SEC - 2);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_output_retry_due_after_delay(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) + SCHED_OUTPUT_RETRY_SEC;

	assert_false(output_retry_due(&s, time(NULL)));
	assert_true(output_retry_due(&s, time(NULL) + SCHED_OUTPUT_RETRY_SEC));

	destroy_test_scheduler(&s);
}

static void test_poll_interval_clamps_to_output_retry(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* A pending retry 20s out must pull the idle interval down to 20s. */
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) + SCHED_OUTPUT_RETRY_SEC;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= SCHED_OUTPUT_RETRY_SEC - 2 && interval <= SCHED_OUTPUT_RETRY_SEC);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_output_retry_past_due(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* A retry already due must wake the loop promptly. */
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) - 1;

	int interval = compute_poll_interval(&s);
	assert_int_equal(interval, 1);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_clamps_to_watchdog(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* An armed watchdog 10s out must pull the idle interval down to 10s. */
	s.acted_started = true;
	s.acted_stopped = false;
	s.watchdog_deadline = time(NULL) + 10;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= 8 && interval <= 10);

	destroy_test_scheduler(&s);
}

static void test_output_retry_signals_start(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-r2", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_retry_extends_watchdog_window(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-rw", "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	s.action = SCHED_ACTION_NONE;

	/* A due retry and a past watchdog deadline in the same poll. */
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) - 1;
	s.watchdog_deadline = time(NULL) - 1;
	s.watchdog_restarts = 0;
	s.watchdog_gave_up = false;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);
	assert_true(s.watchdog_deadline >= time(NULL) + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC - 2);
	assert_int_equal(s.watchdog_restarts, 0);

	/* The next poll is before the new deadline, so no RESTART. */
	s.action = SCHED_ACTION_NONE;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_output_retry_stops_when_live(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) - 1;
	s.broadcast_live = true;

	assert_false(output_retry_due(&s, time(NULL)));

	destroy_test_scheduler(&s);
}

static void test_output_retry_stops_after_end(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) - 1;
	sched_atomic_store(&s.stop_lag_minutes, 2);
	s.cached_end_epoch = time(NULL) - 180;

	assert_false(output_retry_due(&s, time(NULL)));

	destroy_test_scheduler(&s);
}

static void test_output_retry_ignored_when_not_started(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_retry_ignored_after_user_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.acted_started = true;
	s.user_stopped = true;
	sched_atomic_store(&s.output_failure_event, 1);

	scheduler_poll_once(&s);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

/* Arm a due output retry for a tracked broadcast. */
static void setup_due_retry(scheduler_t *s, const char *id, time_t now)
{
	s->acted_started = true;
	s->acted_stopped = false;
	s->broadcast_live = false;
	snprintf(s->acted_broadcast_id, sizeof(s->acted_broadcast_id), "%s", id);
	s->cached_start_epoch = now - 60;
	s->cached_end_epoch = now + 3600;
	s->output_retry_pending = true;
	s->output_retry_at = now - 1;
}

static void test_output_retry_cleared_when_live(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-rl", now);
	make_broadcast(&mock_broadcast, "bc-rl", "live", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_not_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_retry_cleared_when_ended(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-re", now);
	make_broadcast(&mock_broadcast, "bc-re", "ended", now - 3600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_not_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_retry_cleared_when_deleted(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-rd", now);
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;

	scheduler_poll_once(&s);
	assert_int_not_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_retry_cleared_when_broadcast_changes(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-ro", now);
	make_broadcast(&mock_broadcast, "bc-rn", "scheduled", now + 600, now + 7200, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;

	scheduler_poll_once(&s);
	assert_int_not_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);
	assert_string_equal(s.acted_broadcast_id, "bc-rn");

	destroy_test_scheduler(&s);
}

static void test_output_retry_fires_on_api_error(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-ra", now);
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_api_error_keeps_restart_activity(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-ae", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	/* A watchdog restart sets Last Event. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	assert_true(strstr(s.last_activity, "Restarting") != NULL);
	s.action = SCHED_ACTION_NONE;

	/* An API error must not replace the restart line. */
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_true(strstr(s.last_activity, "Restarting") != NULL);
	assert_string_equal(s.status_text, "Connection problem — check your internet (retrying)");

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* Manual stop tests                                                  */
/* ================================================================== */

static void test_user_stop_disables_watchdog_and_retry(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-u1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) + SCHED_OUTPUT_RETRY_SEC;
	sched_atomic_store(&s.user_stop_event, 1);
	scheduler_poll_once(&s);

	assert_true(s.user_stopped);
	assert_true(s.acted_stopped);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_false(s.output_retry_pending);
	assert_string_equal(s.status_text, "Stopped by user");

	destroy_test_scheduler(&s);
}

static void test_user_stop_ignored_when_not_started(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	sched_atomic_store(&s.user_stop_event, 1);
	scheduler_poll_once(&s);
	assert_false(s.user_stopped);
	assert_false(s.acted_stopped);

	destroy_test_scheduler(&s);
}

static void test_user_stop_cancels_queued_restart(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	s.action = SCHED_ACTION_RESTART;
	scheduler_note_user_stop(&s);

	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_NONE);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_user_stop_cancels_queued_start(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	s.action = SCHED_ACTION_START;
	scheduler_note_user_stop(&s);

	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_NONE);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_user_stop_does_not_suppress_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	s.action = SCHED_ACTION_STOP;
	scheduler_note_user_stop(&s);

	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_STOP);

	destroy_test_scheduler(&s);
}

static void test_user_stop_latch_clears_on_new_broadcast(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-l1", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	s.action = SCHED_ACTION_NONE;

	scheduler_note_user_stop(&s);
	assert_true(scheduler_user_stop_latched(&s));

	/* A new broadcast clears the latch and may start. */
	make_broadcast(&mock_broadcast, "bc-l2", "scheduled", now + 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_false(scheduler_user_stop_latched(&s));
	assert_int_equal(s.action, SCHED_ACTION_START);

	destroy_test_scheduler(&s);
}

static void test_user_stop_before_start_clears_latch(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);

	/* Track a broadcast outside its start window; Sync has not started. */
	make_broadcast(&mock_broadcast, "bc-l3", "scheduled", now + 300, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_false(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/* A manual stop before Sync starts must not latch. */
	scheduler_note_user_stop(&s);
	scheduler_poll_once(&s);
	assert_false(scheduler_user_stop_latched(&s));
	assert_false(s.user_stopped);

	/* At the trigger time the scheduled START still fires. */
	make_broadcast(&mock_broadcast, "bc-l3", "scheduled", now + 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_START);

	destroy_test_scheduler(&s);
}

static void test_user_stop_with_restart_pending_cancels_restart(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-u2", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_RESTART;

	/* The user stops the stream while the restart is pending. */
	scheduler_note_user_stop(&s);
	assert_true(scheduler_user_stop_latched(&s));
	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_NONE);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	/* The poll records the user stop for the tracked broadcast. */
	scheduler_poll_once(&s);
	assert_true(s.user_stopped);
	assert_true(s.acted_stopped);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_false(s.output_retry_pending);

	destroy_test_scheduler(&s);
}

static void test_output_stop_classification(void **state)
{
	(void)state;

	/*
	 * A stop Sync requested is SYNC. Classification no longer depends on
	 * whether a restart is pending.
	 */
	assert_int_equal(scheduler_classify_output_stop(true, true), SCHED_OUTPUT_STOP_SYNC);
	assert_int_equal(scheduler_classify_output_stop(true, false), SCHED_OUTPUT_STOP_SYNC);
	/* A successful stop is a user stop; a failed one schedules a retry. */
	assert_int_equal(scheduler_classify_output_stop(false, true), SCHED_OUTPUT_STOP_USER);
	assert_int_equal(scheduler_classify_output_stop(false, false), SCHED_OUTPUT_STOP_FAILURE);
}

/* ================================================================== */
/* Action runner tests                                                */
/* ================================================================== */

static void init_runner_test(scheduler_t *s, sched_runner_t *r)
{
	init_test_scheduler(s);
	sched_atomic_store(&s->running, 1);
	sched_runner_init(r);
}

static void test_runner_start_from_schedule(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_START);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1001, true), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_restart_waits_for_stopped_event(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_true(r.restart_pending);
	assert_true(r.sync_stop_requested);

	/* The Sync stop is not a user stop. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_false(r.sync_stop_requested);
	assert_false(scheduler_user_stop_latched(&s));

	/* No start before STREAMING_STOPPED, however long the wait. */
	assert_int_equal(sched_runner_tick(&r, &s, 1100, false), SCHED_RUNNER_NONE);

	/* The delay counts from STREAMING_STOPPED. */
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1100));
	assert_int_equal(sched_runner_tick(&r, &s, 1100 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1100 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);
	assert_false(r.restart_pending);
	assert_false(r.restart_stream_fully_stopped);

	destroy_test_scheduler(&s);
}

static void test_runner_restart_when_already_stopped(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_RESTART_WAIT);
	assert_true(r.restart_pending);
	assert_false(r.sync_stop_requested);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);
	assert_false(r.restart_pending);

	destroy_test_scheduler(&s);
}

static void test_streaming_stopped_without_restart_is_ignored(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	assert_false(sched_runner_on_streaming_stopped(&r, &s, 1000));
	assert_false(r.restart_stream_fully_stopped);

	/* The stop is still recorded for the start delay. */
	assert_int_equal(r.last_stop_time, 1000);
	assert_int_equal(s.last_stop_epoch, 1000);

	destroy_test_scheduler(&s);
}

static void test_runner_stop_marks_sync_stop(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP);
	assert_true(r.sync_stop_requested);

	/* The next output stop is SYNC, even with a failure code. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, false), SCHED_OUTPUT_STOP_SYNC);
	assert_false(r.sync_stop_requested);
	assert_int_equal(s.output_failure_event, 0);
	assert_false(scheduler_user_stop_latched(&s));

	/* A later stop with the flag clear is a user stop. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	assert_true(scheduler_user_stop_latched(&s));

	destroy_test_scheduler(&s);
}

static void test_runner_user_stop_cancels_restart(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1002));

	/* The user starts the stream by hand, then stops it. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	assert_true(scheduler_user_stop_latched(&s));
	assert_int_equal(s.user_stop_event, 1);

	/* The restart is canceled: no start after the delay. */
	assert_int_equal(sched_runner_tick(&r, &s, 1002 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_false(r.restart_stream_fully_stopped);

	destroy_test_scheduler(&s);
}

static void test_runner_failure_during_restart_no_retry(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_RESTART_WAIT);

	assert_int_equal(sched_runner_on_output_stop(&r, &s, false), SCHED_OUTPUT_STOP_FAILURE_IN_RESTART);
	assert_int_equal(s.output_failure_event, 0);
	assert_false(scheduler_user_stop_latched(&s));
	assert_true(r.restart_pending);

	destroy_test_scheduler(&s);
}

static void test_runner_failure_schedules_retry(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	assert_int_equal(sched_runner_on_output_stop(&r, &s, false), SCHED_OUTPUT_STOP_FAILURE);
	assert_int_equal(s.output_failure_event, 1);
	assert_false(scheduler_user_stop_latched(&s));

	destroy_test_scheduler(&s);
}

static void test_runner_output_stop_ignored_when_not_running(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	sched_atomic_store(&s.running, 0);
	r.sync_stop_requested = 1;

	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_IGNORE);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, false), SCHED_OUTPUT_STOP_IGNORE);
	assert_false(scheduler_user_stop_latched(&s));
	assert_int_equal(s.output_failure_event, 0);

	destroy_test_scheduler(&s);
}

static void test_runner_stale_sync_stop_clears(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	/* A STOP while OBS is already stopped never gets a stop signal. */
	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_STOP);
	assert_true(r.sync_stop_requested);

	assert_int_equal(sched_runner_tick(&r, &s, 1010, false), SCHED_RUNNER_NONE);
	assert_true(r.sync_stop_requested);

	/* An active stream keeps the flag for its stop signal. */
	assert_int_equal(sched_runner_tick(&r, &s, 1011, true), SCHED_RUNNER_NONE);
	assert_true(r.sync_stop_requested);

	assert_int_equal(sched_runner_tick(&r, &s, 1011, false), SCHED_RUNNER_NONE);
	assert_false(r.sync_stop_requested);

	/* A later stop is then a user stop. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);

	destroy_test_scheduler(&s);
}

/*
 * Start a stream for a scheduled broadcast, then drive a watchdog RESTART
 * through the runner up to the start of the restart delay at `stopped_at`.
 */
static void start_then_restart(scheduler_t *s, sched_runner_t *r, const char *id, time_t stopped_at)
{
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, id, "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(s);
	assert_int_equal(sched_runner_tick(r, s, stopped_at, false), SCHED_RUNNER_START);

	s->watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(s);
	assert_int_equal(sched_runner_tick(r, s, stopped_at, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(r, s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(r, s, stopped_at));
}

static void test_runner_deleted_during_restart_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_restart(&s, &r, "bc-rd1", 1000);

	/* The broadcast is deleted during the restart delay. */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_false(r.restart_stream_fully_stopped);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_stop_during_restart_stops_manual_stream(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_restart(&s, &r, "bc-rm1", 1000);

	/* The broadcast is deleted while the user streams by hand. */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, true), SCHED_RUNNER_STOP);
	assert_false(r.restart_pending);
	assert_true(r.sync_stop_requested);

	destroy_test_scheduler(&s);
}

static void test_runner_ended_during_restart_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_restart(&s, &r, "bc-re1", 1000);

	/* The broadcast ends during the restart delay. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-re1", "ended", now - 60, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_watchdog_no_restart_near_stop_time(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-wl", "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	s.action = SCHED_ACTION_NONE;

	/*
	 * The stop trigger (end + 2 min lag) is 20s away, so a restart
	 * would start after it. The watchdog gives up instead.
	 */
	make_broadcast(&mock_broadcast, "bc-wl", "scheduled", now - 60, now - 100, false);
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(s.watchdog_restarts, 0);
	assert_true(s.watchdog_gave_up);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_false(s.acted_stopped);
	assert_string_equal(s.status_text, "Stream did not go live");

	destroy_test_scheduler(&s);
}

static void test_watchdog_restarts_when_stop_is_far(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	s.acted_started = true;
	s.watchdog_deadline = 1000;
	sched_atomic_store(&s.stop_lag_minutes, 2);

	/* The restart ends at 1031, one second before the stop at 1032. */
	s.cached_end_epoch = 912;
	assert_true(watchdog_restart_due(&s, true, false, 1001));
	assert_false(watchdog_give_up_due(&s, true, false, 1001));

	/* The restart would end exactly at the stop trigger. */
	s.cached_end_epoch = 911;
	assert_false(watchdog_restart_due(&s, true, false, 1001));
	assert_true(watchdog_give_up_due(&s, true, false, 1001));

	destroy_test_scheduler(&s);
}

static void test_retry_after_cached_stop_keeps_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	time_t now = time(NULL);
	setup_due_retry(&s, "bc-rs", now);
	s.watchdog_deadline = now + 60;
	s.cached_end_epoch = now - 200;

	/* The cached stop fires first in the poll, then the due retry. */
	check_cached_stop(&s, now);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_false(fire_output_retry(&s));
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_false(s.output_retry_pending);
	assert_int_equal(s.watchdog_deadline, now + 60);

	destroy_test_scheduler(&s);
}

static void test_runner_sync_off_cancels_restart(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1002));

	/* Sync is turned off during the restart delay. */
	sched_atomic_store(&s.running, 0);
	assert_int_equal(sched_runner_tick(&r, &s, 1003, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_false(r.restart_stream_fully_stopped);
	assert_false(r.sync_stop_requested);

	/* Sync is turned on again after the delay: no start. */
	sched_atomic_store(&s.running, 1);
	assert_int_equal(sched_runner_tick(&r, &s, 1002 + SCHED_RESTART_DELAY_SEC + 5, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

/* Wait until the scheduler thread has finished its first poll and waits. */
static void wait_for_poll_thread(scheduler_t *s)
{
	struct timespec pause = {0, 20 * 1000 * 1000};

	while (!sched_atomic_load(&s->first_poll_done) || scheduler_get_next_poll_epoch(s) == 0)
		nanosleep(&pause, NULL);
	nanosleep(&pause, NULL);
}

static void test_scheduler_start_clears_queued_action(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	assert_true(scheduler_start(&s));
	wait_for_poll_thread(&s);

	/* A START queued when Sync is turned off must not survive a restart. */
	sched_atomic_store(&s.action, SCHED_ACTION_START);
	scheduler_stop(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);

	assert_true(scheduler_start(&s));
	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_NONE);
	wait_for_poll_thread(&s);
	scheduler_stop(&s);

	destroy_test_scheduler(&s);
}

static void test_watchdog_waits_for_output_retry(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-wr", "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	s.action = SCHED_ACTION_NONE;

	/* The output fails and a retry is pending past the deadline. */
	sched_atomic_store(&s.output_failure_event, 1);
	scheduler_poll_once(&s);
	assert_true(s.output_retry_pending);

	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(s.watchdog_restarts, 0);
	assert_true(s.output_retry_pending);

	/* At the restart cap, a pending retry also holds the give-up. */
	s.watchdog_restarts = SCHED_WATCHDOG_MAX_RESTARTS;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.watchdog_gave_up);
	assert_true(s.watchdog_deadline > 0);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_retry_holds_watchdog(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	/* A pending retry 20s out wins over a watchdog deadline 5s out. */
	s.acted_started = true;
	s.output_retry_pending = true;
	s.output_retry_at = time(NULL) + SCHED_OUTPUT_RETRY_SEC;
	s.watchdog_deadline = time(NULL) + 5;

	int interval = compute_poll_interval(&s);
	assert_true(interval >= SCHED_OUTPUT_RETRY_SEC - 2 && interval <= SCHED_OUTPUT_RETRY_SEC);

	destroy_test_scheduler(&s);
}

static void test_watchdog_window_after_transition_restart(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-t1", "live", now - 3600, now + 60, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_true(s.acted_started);
	s.action = SCHED_ACTION_NONE;

	/* The next broadcast starts now: a TRANSITION. */
	make_broadcast(&mock_broadcast, "bc-t2", "scheduled", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);
	assert_true(s.transition_restart);
	s.action = SCHED_ACTION_NONE;

	/* The START for the new broadcast waits out the restart delay too. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	time_t armed = time(NULL);
	assert_true(s.watchdog_deadline >= now + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);
	assert_true(s.watchdog_deadline <= armed + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);
	assert_false(s.transition_restart);

	destroy_test_scheduler(&s);
}

static void test_watchdog_window_without_transition(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	/* A broadcast that replaces one Sync never started gets 90s. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-t3", "scheduled", now + 600, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_false(s.acted_started);

	make_broadcast(&mock_broadcast, "bc-t4", "scheduled", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.transition_restart);
	assert_true(s.watchdog_deadline >= now + SCHED_WATCHDOG_SEC);
	assert_true(s.watchdog_deadline <= time(NULL) + SCHED_WATCHDOG_SEC);

	destroy_test_scheduler(&s);
}

/*
 * Stream broadcast `old_id`, signal a transition to `new_id`, which starts
 * now, and drive the runner up to the start of the restart delay at
 * `stopped_at`. The new broadcast is tracked but has no START yet.
 */
static void start_then_transition(scheduler_t *s, sched_runner_t *r, const char *old_id, const char *new_id,
				  bool simulated, time_t stopped_at)
{
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, old_id, "live", now - 3600, now + 60, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(s);
	assert_int_equal(sched_runner_tick(r, s, stopped_at - 100, false), SCHED_RUNNER_START);

	make_broadcast(&mock_broadcast, new_id, "scheduled", now - 10, now + 3600, simulated);
	scheduler_poll_once(s);
	assert_int_equal(s->action, SCHED_ACTION_TRANSITION);
	assert_string_equal(s->acted_broadcast_id, new_id);
	assert_false(s->acted_started);

	assert_int_equal(sched_runner_tick(r, s, stopped_at - 1, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(r, s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(r, s, stopped_at));
}

static void test_runner_transition_restarts_and_streams(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tr1", "bc-tr2", false, 1000);

	/* The next poll signals START for the new broadcast in the delay. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);

	/* The runner holds the START until the delay ends. */
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);
	assert_false(r.restart_pending);
	assert_false(r.restart_needs_start);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, true), SCHED_RUNNER_NONE);

	/* The stream for the new broadcast stops at its end as usual. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-tr2", "ended", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, 1100, true), SCHED_RUNNER_STOP);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_late_start_no_extra_delay(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tl1", "bc-tl2", false, 1000);

	/* The delay ends before the poll signals START: no start yet. */
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);

	/* A START that arrives later starts at once. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_simulated_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-ts1", "bc-ts2", true, 1000);

	/* The new broadcast is simulated-live, so no START is signaled. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_true(s.acted_stopped);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_turns_simulated_withdraws_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tw1", "bc-tw2", false, 1000);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);

	/* The new broadcast turns simulated-live during the delay. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-tw2", "scheduled", now - 10, now + 3600, true);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_true(s.acted_stopped);
	assert_int_equal(s.watchdog_deadline, 0);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_deleted_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-td1", "bc-td2", false, 1000);

	/* The new broadcast is deleted before its START. */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_deleted_after_start_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tx1", "bc-tx2", false, 1000);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);

	/* The new broadcast is deleted after its START was queued. */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_ended_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-te1", "bc-te2", false, 1000);

	/* The new broadcast ends before its START. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-te2", "ended", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_outside_window_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tn1", "bc-tn2", false, 1000);

	/* The new broadcast moves out of its start window. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-tn2", "scheduled", now + 600, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_started);
	assert_false(s.transition_restart);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);

	/* A later manual stop is not a stop during the transition. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	scheduler_poll_once(&s);
	assert_false(scheduler_user_stop_latched(&s));
	assert_false(s.user_stopped);

	destroy_test_scheduler(&s);
}

/* An outage after a transition starts the new broadcast from fresh cache. */
static void check_transition_failopen_starts(int fetch_error)
{
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-ta1", "bc-ta2", false, 1000);

	mock_fetch_result = fetch_error;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_false(s.transition_restart);
	assert_string_equal(s.status_text, "API unavailable — starting broadcast from cached data");

	/* The watchdog window includes the restart delay. */
	time_t now = time(NULL);
	assert_true(s.watchdog_deadline >= now - 2 + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);
	assert_true(s.watchdog_deadline <= now + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	/* Later failed polls do not start it again. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_api_error_starts_from_cache(void **state)
{
	(void)state;
	check_transition_failopen_starts(SUBSPLASH_FETCH_API_ERROR);
}

static void test_runner_transition_auth_error_starts_from_cache(void **state)
{
	(void)state;
	check_transition_failopen_starts(SUBSPLASH_FETCH_AUTH_ERROR);
}

static void test_runner_transition_api_error_stale_cache_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tg1", "bc-tg2", false, 1000);
	s.last_fetch_ok_epoch = time(NULL) - SCHED_TRANSITION_FAILOPEN_MAX_AGE_SEC - 1;

	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_started);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	/* The API recovers and the new broadcast starts. */
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 5, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_api_error_simulated_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tv1", "bc-tv2", true, 1000);
	assert_true(s.cached_simulated_live);

	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_api_error_outside_window_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tz1", "bc-tz2", false, 1000);
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	time_t start = s.cached_start_epoch;

	/* Before the start trigger. */
	s.cached_start_epoch = time(NULL) + 600;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	/* At or after the end. */
	s.cached_start_epoch = start;
	s.cached_end_epoch = time(NULL);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_false(s.acted_started);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_api_error_after_user_stop_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tk1", "bc-tk2", false, 1000);

	/* The user stops during the delay, then the API fails. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_true(s.user_stopped);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_api_error_after_list_drop_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tj1", "bc-tj2", false, 1000);

	/* The new broadcast drops from the list, then the API fails. */
	mock_fetch_result = SUBSPLASH_FETCH_NO_DATA;
	memset(&mock_broadcast, 0, sizeof(mock_broadcast));
	mock_by_id_result = SUBSPLASH_FETCH_NOT_FOUND;
	scheduler_poll_once(&s);
	assert_int_equal(s.last_fetch_ok_epoch, 0);

	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_user_stop_in_delay_keeps_stopped(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tu1", "bc-tu2", false, 1000);

	/* The user starts and stops a stream by hand during the delay. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	assert_true(scheduler_user_stop_latched(&s));

	/* The poll handles the stop before the runner sees the latch. */
	scheduler_poll_once(&s);
	assert_true(scheduler_user_stop_latched(&s));
	assert_true(s.user_stopped);
	assert_true(s.acted_stopped);
	assert_false(s.transition_restart);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_string_equal(s.status_text, "Stopped by user");

	assert_int_equal(sched_runner_tick(&r, &s, 1005, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	/* Later polls never start the new broadcast. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC + 1, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_user_stop_before_tick_keeps_stopped(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-tb1", "live", now - 3600, now + 60, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, 900, false), SCHED_RUNNER_START);

	make_broadcast(&mock_broadcast, "bc-tb2", "scheduled", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);

	/* The user stops the old stream before the runner takes the TRANSITION. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	scheduler_poll_once(&s);
	assert_true(scheduler_user_stop_latched(&s));
	assert_true(s.user_stopped);

	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(s.action, SCHED_ACTION_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_user_stop_after_start_queued(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tq1", "bc-tq2", false, 1000);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);

	/* A user stop after the START was queued cancels it too. */
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	scheduler_poll_once(&s);
	assert_true(scheduler_user_stop_latched(&s));
	assert_true(s.user_stopped);

	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_user_stop_next_broadcast_starts(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	start_then_transition(&s, &r, "bc-tc1", "bc-tc2", false, 1000);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_USER);
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);

	/* A later broadcast gets its normal START. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-tc3", "scheduled", now + 60, now + 7200, false);
	scheduler_poll_once(&s);
	assert_false(scheduler_user_stop_latched(&s));
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1100, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_runner_transition_consumed_at_delay_end_no_start(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	/* A TRANSITION queued during a watchdog restart delay starts nothing. */
	s.action = SCHED_ACTION_RESTART;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_RESTART_WAIT);
	s.action = SCHED_ACTION_TRANSITION;
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_NONE);
	assert_false(r.restart_pending);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_user_stop_cancels_queued_transition(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);

	s.action = SCHED_ACTION_TRANSITION;
	scheduler_note_user_stop(&s);

	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_NONE);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* START hold tests                                                   */
/* ================================================================== */

/* Stream `old_id`, then queue a TRANSITION to `new_id`, which starts now. */
static void queue_transition(scheduler_t *s, sched_runner_t *r, const char *old_id, const char *new_id)
{
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, old_id, "live", now - 3600, now + 60, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(s);
	assert_int_equal(sched_runner_tick(r, s, 900, false), SCHED_RUNNER_START);

	make_broadcast(&mock_broadcast, new_id, "scheduled", now - 10, now + 3600, false);
	scheduler_poll_once(s);
	assert_int_equal(s->action, SCHED_ACTION_TRANSITION);
}

static void test_start_held_behind_queued_transition(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	queue_transition(&s, &r, "bc-h1", "bc-h2");

	/* A poll before the runner takes the TRANSITION holds the START. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);
	assert_false(s.acted_started);
	assert_true(s.transition_restart);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_true(s.start_held);
	assert_int_equal(compute_poll_interval(&s), 1);

	/* The runner stops OBS for the TRANSITION. */
	assert_int_equal(sched_runner_tick(&r, &s, 999, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1000));

	/* The next poll signals START, and it starts at the end of the delay. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_false(s.transition_restart);
	assert_false(s.start_held);
	assert_true(s.watchdog_deadline > 0);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	destroy_test_scheduler(&s);
}

static void test_start_held_behind_queued_restart(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	/* A broadcast in its start window while a RESTART is queued. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-h3", "scheduled", now - 10, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	snprintf(s.acted_broadcast_id, sizeof(s.acted_broadcast_id), "bc-h3");
	sched_atomic_store(&s.action, SCHED_ACTION_RESTART);

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	assert_false(s.acted_started);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_int_equal(compute_poll_interval(&s), 1);

	assert_int_equal(sched_runner_tick(&r, &s, 999, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1000));

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	destroy_test_scheduler(&s);
}

static void test_output_retry_held_behind_queued_restart(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-h4", "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, 900, false), SCHED_RUNNER_START);

	/* The watchdog queues a RESTART, then the output fails before the runner takes it. */
	s.watchdog_deadline = time(NULL) - 1;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, false), SCHED_OUTPUT_STOP_FAILURE);
	scheduler_poll_once(&s);
	assert_true(s.output_retry_pending);

	/* The retry comes due while the RESTART is still queued: it is held. */
	s.output_retry_at = time(NULL) - 1;
	time_t deadline = s.watchdog_deadline;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_RESTART);
	assert_true(s.output_retry_pending);
	assert_true(s.start_held);
	assert_int_equal(s.watchdog_deadline, deadline);
	assert_int_equal(s.watchdog_restarts, 1);
	assert_int_equal(compute_poll_interval(&s), 1);

	/* The runner takes the RESTART with OBS already stopped. */
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_RESTART_WAIT);

	/* The next poll signals the retry START. */
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.output_retry_pending);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	destroy_test_scheduler(&s);
}

static void test_cache_start_held_behind_queued_transition(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	queue_transition(&s, &r, "bc-h5", "bc-h6");

	/* The API fails before the runner takes the TRANSITION. */
	mock_fetch_result = SUBSPLASH_FETCH_API_ERROR;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);
	assert_false(s.acted_started);
	assert_true(s.transition_restart);
	assert_int_equal(s.watchdog_deadline, 0);
	assert_int_equal(compute_poll_interval(&s), 1);

	assert_int_equal(sched_runner_tick(&r, &s, 999, true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, 1000));

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);
	assert_false(s.transition_restart);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	destroy_test_scheduler(&s);
}

static void test_start_held_behind_queued_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-h7", "scheduled", now - 10, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	snprintf(s.acted_broadcast_id, sizeof(s.acted_broadcast_id), "bc-h7");
	sched_atomic_store(&s.action, SCHED_ACTION_STOP);

	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_STOP);
	assert_false(s.acted_started);

	/* Once the runner takes the STOP, the next poll signals START. */
	assert_int_equal(scheduler_consume_action(&s), SCHED_ACTION_STOP);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.acted_started);

	destroy_test_scheduler(&s);
}

static void test_poll_interval_ignores_cleared_hold(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	/* A poll that signals START clears the hold, so the interval is normal. */
	time_t now = time(NULL);
	s.start_held = true;
	make_broadcast(&mock_broadcast, "bc-h8", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_false(s.start_held);
	assert_true(compute_poll_interval(&s) > 1);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* Stop delay tests                                                   */
/* ================================================================== */

static void test_runner_start_waits_after_sync_stop_across_sync_toggle(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	/* Sync stops the stream, and OBS reports the stop at 1003. */
	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	assert_false(sched_runner_on_streaming_stopped(&r, &s, 1003));

	/* Sync is turned off and on again. */
	sched_atomic_store(&s.running, 0);
	assert_int_equal(sched_runner_tick(&r, &s, 1004, false), SCHED_RUNNER_NONE);
	sched_atomic_store(&s.running, 1);

	/* A START within the delay waits and stays queued. */
	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 1005, false), SCHED_RUNNER_NONE);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1003 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(sched_runner_tick(&r, &s, 1003 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_START);
	assert_int_equal(s.action, SCHED_ACTION_NONE);

	destroy_test_scheduler(&s);
}

static void test_runner_start_waits_after_sync_stop_request(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	/* A STOP with OBS already stopped sends no STREAMING_STOPPED. */
	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, false), SCHED_RUNNER_STOP);
	sched_atomic_store(&s.running, 0);
	assert_int_equal(sched_runner_tick(&r, &s, 1001, false), SCHED_RUNNER_NONE);
	sched_atomic_store(&s.running, 1);

	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_runner_start_waits_after_user_stop(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	/* The user stops a stream while Sync is off. */
	sched_atomic_store(&s.running, 0);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_IGNORE);
	assert_false(sched_runner_on_streaming_stopped(&r, &s, 1000));
	sched_atomic_store(&s.running, 1);

	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 1010, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1000 + SCHED_RESTART_DELAY_SEC, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_runner_stop_delay_takes_other_actions(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	assert_false(sched_runner_on_streaming_stopped(&r, &s, 1000));

	/* A STOP in the delay is not held. */
	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1005, true), SCHED_RUNNER_STOP);

	/* A TRANSITION in the delay waits its own restart delay. */
	s.action = SCHED_ACTION_TRANSITION;
	assert_int_equal(sched_runner_tick(&r, &s, 1010, false), SCHED_RUNNER_RESTART_WAIT);
	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 1010 + SCHED_RESTART_DELAY_SEC - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, 1010 + SCHED_RESTART_DELAY_SEC, false),
			 SCHED_RUNNER_START_AFTER_RESTART);

	destroy_test_scheduler(&s);
}

static void test_runner_start_long_after_stop_not_delayed(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);

	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, 1000, true), SCHED_RUNNER_STOP);
	assert_false(sched_runner_on_streaming_stopped(&r, &s, 1002));
	sched_atomic_store(&s.running, 0);
	assert_int_equal(sched_runner_tick(&r, &s, 1003, false), SCHED_RUNNER_NONE);
	sched_atomic_store(&s.running, 1);

	/* A scheduled START an hour later starts on its first tick. */
	s.action = SCHED_ACTION_START;
	assert_int_equal(sched_runner_tick(&r, &s, 4600, false), SCHED_RUNNER_START);

	destroy_test_scheduler(&s);
}

static void test_watchdog_arms_from_earliest_start_after_stop(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	/* Sync stops a stream, and OBS reports the stop 2s later. */
	time_t stopped = time(NULL) - 3;
	s.action = SCHED_ACTION_STOP;
	assert_int_equal(sched_runner_tick(&r, &s, stopped - 2, true), SCHED_RUNNER_STOP);
	assert_false(sched_runner_on_streaming_stopped(&r, &s, stopped));
	time_t earliest = stopped + SCHED_RESTART_DELAY_SEC;

	/* A broadcast that already started gets its START within the delay. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-we1", "scheduled", now - 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(s.watchdog_deadline, earliest + SCHED_WATCHDOG_SEC);

	/* The runner starts at the earliest time, so the stream gets the full window. */
	assert_int_equal(sched_runner_tick(&r, &s, earliest - 1, false), SCHED_RUNNER_NONE);
	assert_int_equal(sched_runner_tick(&r, &s, earliest, false), SCHED_RUNNER_START);
	assert_true(s.watchdog_deadline - earliest >= SCHED_WATCHDOG_SEC);

	destroy_test_scheduler(&s);
}

static void test_watchdog_future_start_ignores_old_stop(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	/* A recent stop ends its delay before the broadcast starts. */
	time_t now = time(NULL);
	assert_false(sched_runner_on_streaming_stopped(&r, &s, now - 5));
	make_broadcast(&mock_broadcast, "bc-we2", "scheduled", now + 60, now + 3600, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_int_equal(s.watchdog_deadline, now + 60 + SCHED_WATCHDOG_SEC);

	destroy_test_scheduler(&s);
}

static void test_watchdog_transition_deadline_unchanged_by_stop(void **state)
{
	(void)state;
	scheduler_t s;
	sched_runner_t r;
	init_runner_test(&s, &r);
	reset_mocks();

	/* Drive a transition through the runner in real time. */
	time_t now = time(NULL);
	make_broadcast(&mock_broadcast, "bc-wt1", "live", now - 3600, now + 60, false);
	mock_fetch_result = SUBSPLASH_FETCH_OK;
	scheduler_poll_once(&s);
	assert_int_equal(sched_runner_tick(&r, &s, now - 200, false), SCHED_RUNNER_START);

	make_broadcast(&mock_broadcast, "bc-wt2", "scheduled", now - 10, now + 3600, false);
	scheduler_poll_once(&s);
	assert_int_equal(s.action, SCHED_ACTION_TRANSITION);
	assert_int_equal(sched_runner_tick(&r, &s, time(NULL), true), SCHED_RUNNER_STOP_FOR_RESTART);
	assert_int_equal(sched_runner_on_output_stop(&r, &s, true), SCHED_OUTPUT_STOP_SYNC);
	time_t stopped = time(NULL);
	assert_true(sched_runner_on_streaming_stopped(&r, &s, stopped));

	/* The deadline adds the transition delay once, not twice. */
	time_t before = time(NULL);
	scheduler_poll_once(&s);
	time_t after = time(NULL);
	assert_int_equal(s.action, SCHED_ACTION_START);
	assert_true(s.watchdog_deadline >= before + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);
	assert_true(s.watchdog_deadline <= after + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);
	assert_true(s.watchdog_deadline >= stopped + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC);

	destroy_test_scheduler(&s);
}

static void test_sync_toggle_keeps_scheduler_last_stop(void **state)
{
	(void)state;
	scheduler_t s;
	init_test_scheduler(&s);
	reset_mocks();

	s.last_stop_epoch = 1000;
	assert_true(scheduler_start(&s));
	wait_for_poll_thread(&s);
	scheduler_stop(&s);
	assert_true(scheduler_start(&s));
	assert_int_equal(s.last_stop_epoch, 1000);
	wait_for_poll_thread(&s);
	scheduler_stop(&s);

	destroy_test_scheduler(&s);
}

/* ================================================================== */
/* main                                                               */
/* ================================================================== */

int main(void)
{
	const struct CMUnitTest tests[] = {
		/* backoff */
		cmocka_unit_test(test_backoff_zero_failures),
		cmocka_unit_test(test_backoff_negative_failures),
		cmocka_unit_test(test_backoff_one_failure),
		cmocka_unit_test(test_backoff_two_failures),
		cmocka_unit_test(test_backoff_cap),
		/* cached stop */
		cmocka_unit_test(test_cached_stop_no_cache),
		cmocka_unit_test(test_cached_stop_before_trigger),
		cmocka_unit_test(test_cached_stop_at_trigger),
		cmocka_unit_test(test_cached_stop_already_stopped),
		/* poll */
		cmocka_unit_test(test_poll_api_error),
		cmocka_unit_test(test_poll_no_data),
		cmocka_unit_test(test_poll_start_in_window),
		cmocka_unit_test(test_poll_before_start_window),
		cmocka_unit_test(test_poll_stop_past_end),
		cmocka_unit_test(test_poll_transition_far_future_stops),
		cmocka_unit_test(test_poll_broadcast_transition_in_start_window),
		cmocka_unit_test(test_poll_simulated_live_skip),
		cmocka_unit_test(test_poll_simulated_then_transition_no_restart),
		cmocka_unit_test(test_poll_terminal_status_stop),
		cmocka_unit_test(test_poll_no_data_fallback_by_id),
		cmocka_unit_test(test_poll_deleted_broadcast_stops),
		cmocka_unit_test(test_poll_deleted_broadcast_not_started_no_stop),
		/* adaptive poll interval */
		cmocka_unit_test(test_poll_interval_no_cached_event),
		cmocka_unit_test(test_poll_interval_event_far_away),
		cmocka_unit_test(test_poll_interval_event_proportional),
		cmocka_unit_test(test_poll_interval_event_imminent),
		cmocka_unit_test(test_poll_interval_event_past_trigger),
		cmocka_unit_test(test_poll_interval_clamp_to_exact),
		cmocka_unit_test(test_poll_interval_pending_stop_after_list_drop),
		cmocka_unit_test(test_poll_interval_pending_stop_clamps_start_interval),
		cmocka_unit_test(test_poll_interval_pending_stop_past_due),
		cmocka_unit_test(test_poll_interval_not_started_ignores_end),
		cmocka_unit_test(test_poll_interval_already_stopped_ignores_end),
		cmocka_unit_test(test_scheduler_marks_sync_enabled_only_while_running),
		cmocka_unit_test(test_configure_while_running_updates_client_in_place),
		/* start offset */
		cmocka_unit_test(test_start_offset_delays_trigger),
		cmocka_unit_test(test_start_offset_fires_at_trigger),
		/* watchdog */
		cmocka_unit_test(test_watchdog_arms_on_start),
		cmocka_unit_test(test_watchdog_deadline_uses_now_when_start_passed),
		cmocka_unit_test(test_watchdog_restarts_when_not_live),
		cmocka_unit_test(test_watchdog_caps_at_three_restarts),
		cmocka_unit_test(test_watchdog_give_up_status_persists),
		cmocka_unit_test(test_watchdog_give_up_clears_on_new_broadcast),
		cmocka_unit_test(test_last_event_survives_monitoring_poll),
		cmocka_unit_test(test_output_retry_delay_backs_off),
		cmocka_unit_test(test_output_retry_backoff_resets_when_live),
		cmocka_unit_test(test_watchdog_disarms_when_live),
		cmocka_unit_test(test_watchdog_resets_on_new_broadcast),
		cmocka_unit_test(test_watchdog_skips_simulated),
		cmocka_unit_test(test_watchdog_skips_after_user_stop),
		/* output retry */
		cmocka_unit_test(test_output_failure_schedules_retry),
		cmocka_unit_test(test_output_retry_due_after_delay),
		cmocka_unit_test(test_poll_interval_clamps_to_output_retry),
		cmocka_unit_test(test_poll_interval_output_retry_past_due),
		cmocka_unit_test(test_poll_interval_clamps_to_watchdog),
		cmocka_unit_test(test_output_retry_signals_start),
		cmocka_unit_test(test_output_retry_extends_watchdog_window),
		cmocka_unit_test(test_output_retry_stops_when_live),
		cmocka_unit_test(test_output_retry_stops_after_end),
		cmocka_unit_test(test_output_retry_ignored_when_not_started),
		cmocka_unit_test(test_output_retry_ignored_after_user_stop),
		cmocka_unit_test(test_output_retry_cleared_when_live),
		cmocka_unit_test(test_output_retry_cleared_when_ended),
		cmocka_unit_test(test_output_retry_cleared_when_deleted),
		cmocka_unit_test(test_output_retry_cleared_when_broadcast_changes),
		cmocka_unit_test(test_output_retry_fires_on_api_error),
		cmocka_unit_test(test_api_error_keeps_restart_activity),
		/* manual stop */
		cmocka_unit_test(test_user_stop_disables_watchdog_and_retry),
		cmocka_unit_test(test_user_stop_ignored_when_not_started),
		cmocka_unit_test(test_user_stop_cancels_queued_restart),
		cmocka_unit_test(test_user_stop_with_restart_pending_cancels_restart),
		cmocka_unit_test(test_user_stop_cancels_queued_start),
		cmocka_unit_test(test_user_stop_does_not_suppress_stop),
		cmocka_unit_test(test_user_stop_latch_clears_on_new_broadcast),
		cmocka_unit_test(test_user_stop_before_start_clears_latch),
		cmocka_unit_test(test_output_stop_classification),
		/* action runner */
		cmocka_unit_test(test_runner_start_from_schedule),
		cmocka_unit_test(test_runner_restart_waits_for_stopped_event),
		cmocka_unit_test(test_runner_restart_when_already_stopped),
		cmocka_unit_test(test_streaming_stopped_without_restart_is_ignored),
		cmocka_unit_test(test_runner_stop_marks_sync_stop),
		cmocka_unit_test(test_runner_user_stop_cancels_restart),
		cmocka_unit_test(test_runner_failure_during_restart_no_retry),
		cmocka_unit_test(test_runner_failure_schedules_retry),
		cmocka_unit_test(test_runner_output_stop_ignored_when_not_running),
		cmocka_unit_test(test_runner_stale_sync_stop_clears),
		cmocka_unit_test(test_runner_deleted_during_restart_no_start),
		cmocka_unit_test(test_runner_ended_during_restart_no_start),
		cmocka_unit_test(test_watchdog_no_restart_near_stop_time),
		cmocka_unit_test(test_watchdog_restarts_when_stop_is_far),
		cmocka_unit_test(test_retry_after_cached_stop_keeps_stop),
		cmocka_unit_test(test_runner_sync_off_cancels_restart),
		cmocka_unit_test(test_scheduler_start_clears_queued_action),
		cmocka_unit_test(test_runner_stop_during_restart_stops_manual_stream),
		cmocka_unit_test(test_watchdog_waits_for_output_retry),
		cmocka_unit_test(test_poll_interval_retry_holds_watchdog),
		cmocka_unit_test(test_watchdog_window_after_transition_restart),
		cmocka_unit_test(test_watchdog_window_without_transition),
		/* transition restart */
		cmocka_unit_test(test_runner_transition_restarts_and_streams),
		cmocka_unit_test(test_runner_transition_late_start_no_extra_delay),
		cmocka_unit_test(test_runner_transition_simulated_no_start),
		cmocka_unit_test(test_runner_transition_turns_simulated_withdraws_start),
		cmocka_unit_test(test_runner_transition_deleted_no_start),
		cmocka_unit_test(test_runner_transition_deleted_after_start_no_start),
		cmocka_unit_test(test_runner_transition_ended_no_start),
		cmocka_unit_test(test_runner_transition_outside_window_no_start),
		cmocka_unit_test(test_runner_transition_api_error_starts_from_cache),
		cmocka_unit_test(test_runner_transition_auth_error_starts_from_cache),
		cmocka_unit_test(test_runner_transition_api_error_stale_cache_no_start),
		cmocka_unit_test(test_runner_transition_api_error_simulated_no_start),
		cmocka_unit_test(test_runner_transition_api_error_outside_window_no_start),
		cmocka_unit_test(test_runner_transition_api_error_after_user_stop_no_start),
		cmocka_unit_test(test_runner_transition_api_error_after_list_drop_no_start),
		cmocka_unit_test(test_runner_transition_user_stop_in_delay_keeps_stopped),
		cmocka_unit_test(test_runner_transition_user_stop_before_tick_keeps_stopped),
		cmocka_unit_test(test_runner_transition_user_stop_after_start_queued),
		cmocka_unit_test(test_runner_transition_user_stop_next_broadcast_starts),
		cmocka_unit_test(test_runner_transition_consumed_at_delay_end_no_start),
		cmocka_unit_test(test_user_stop_cancels_queued_transition),
		/* start hold */
		cmocka_unit_test(test_start_held_behind_queued_transition),
		cmocka_unit_test(test_start_held_behind_queued_restart),
		cmocka_unit_test(test_output_retry_held_behind_queued_restart),
		cmocka_unit_test(test_cache_start_held_behind_queued_transition),
		cmocka_unit_test(test_start_held_behind_queued_stop),
		cmocka_unit_test(test_poll_interval_ignores_cleared_hold),
		/* stop delay */
		cmocka_unit_test(test_runner_start_waits_after_sync_stop_across_sync_toggle),
		cmocka_unit_test(test_runner_start_waits_after_sync_stop_request),
		cmocka_unit_test(test_runner_start_waits_after_user_stop),
		cmocka_unit_test(test_runner_stop_delay_takes_other_actions),
		cmocka_unit_test(test_runner_start_long_after_stop_not_delayed),
		cmocka_unit_test(test_watchdog_arms_from_earliest_start_after_stop),
		cmocka_unit_test(test_watchdog_future_start_ignores_old_stop),
		cmocka_unit_test(test_watchdog_transition_deadline_unchanged_by_stop),
		cmocka_unit_test(test_sync_toggle_keeps_scheduler_last_stop),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
