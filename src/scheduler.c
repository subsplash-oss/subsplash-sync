#include "scheduler.h"

#include "compat-atomics.h"
#include "plugin-support.h"

#include <obs-module.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

static void scheduler_poll_once(scheduler_t *scheduler);
static void *scheduler_thread_func(void *arg);
static bool scheduler_process_events(scheduler_t *scheduler);
static bool watchdog_restart_due(const scheduler_t *scheduler, bool is_scheduled, bool simulated, time_t now);
static bool watchdog_give_up_due(const scheduler_t *scheduler, bool is_scheduled, bool simulated, time_t now);
static bool output_retry_due(const scheduler_t *scheduler, time_t now);

static long start_lead_sec(const scheduler_t *scheduler)
{
	return sched_atomic_load(&scheduler->start_lead_minutes) * 60;
}

static long stop_lag_sec(const scheduler_t *scheduler)
{
	return sched_atomic_load(&scheduler->stop_lag_minutes) * 60;
}

/* ------------------------------------------------------------------ */
/* Jittered backoff: 2s, 4s, 8s ... capped at 60s.                   */
/* ------------------------------------------------------------------ */

static int compute_backoff_sec(int consecutive_failures)
{
	if (consecutive_failures <= 0)
		return 0;

	int base_delay_sec = SCHED_BACKOFF_INITIAL_SEC;
	for (int i = 1; i < consecutive_failures && i < 10; i++)
		base_delay_sec *= 2;

	if (base_delay_sec > SCHED_BACKOFF_MAX_SEC)
		base_delay_sec = SCHED_BACKOFF_MAX_SEC;

	/* Add jitter: 50-100% of the computed delay. */
	int jitter = base_delay_sec / 2 + (rand() % (base_delay_sec / 2 + 1));
	return jitter;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

bool scheduler_init(scheduler_t *scheduler)
{
	memset(scheduler, 0, sizeof(*scheduler));
	pthread_mutex_init(&scheduler->lock, NULL);
	pthread_mutex_init(&scheduler->stop_mutex, NULL);
	pthread_cond_init(&scheduler->stop_cond, NULL);
	srand((unsigned)(time(NULL) ^ getpid()));
	sched_atomic_store(&scheduler->start_lead_minutes, SCHED_DEFAULT_START_LEAD_MINUTES);
	sched_atomic_store(&scheduler->stop_lag_minutes, SCHED_DEFAULT_STOP_LAG_MINUTES);
	scheduler->cached_start_epoch = 0;
	scheduler->cached_end_epoch = 0;
	return true;
}

void scheduler_configure(scheduler_t *scheduler, const char *base_url, const char *client_id, const char *client_secret,
			 const char *app_key, int start_lead_minutes, int stop_lag_minutes)
{
	/* The poll thread can use an initialized client, so update it in place. */
	if (scheduler->api.initialized)
		subsplash_client_update(&scheduler->api, base_url, client_id, client_secret, app_key);
	else
		subsplash_client_init(&scheduler->api, base_url, client_id, client_secret, app_key,
				      sched_atomic_load(&scheduler->running) != 0);
	sched_atomic_store(&scheduler->start_lead_minutes, start_lead_minutes);
	sched_atomic_store(&scheduler->stop_lag_minutes, stop_lag_minutes);
}

bool scheduler_start(scheduler_t *scheduler)
{
	if (sched_atomic_load(&scheduler->running))
		return true;

	sched_atomic_store(&scheduler->action, SCHED_ACTION_NONE);
	scheduler->stop_requested = false;
	sched_atomic_store(&scheduler->running, 1);
	scheduler->acted_started = false;
	scheduler->acted_stopped = false;
	scheduler->acted_broadcast_id[0] = '\0';
	scheduler->cached_start_epoch = 0;
	scheduler->cached_end_epoch = 0;
	scheduler->last_fetch_ok_epoch = 0;
	scheduler->cached_scheduled = false;
	scheduler->cached_live = false;
	scheduler->cached_simulated_live = false;
	scheduler->consecutive_failures = 0;
	scheduler->next_poll_epoch = 0;
	scheduler->first_poll_done = 0;
	scheduler->watchdog_deadline = 0;
	scheduler->watchdog_restarts = 0;
	scheduler->watchdog_gave_up = false;
	scheduler->transition_restart = false;
	scheduler->output_retry_pending = false;
	scheduler->output_retry_at = 0;
	scheduler->output_retry_count = 0;
	scheduler->start_held = false;
	scheduler->user_stopped = false;
	scheduler->broadcast_live = false;
	sched_atomic_store(&scheduler->user_stop_event, 0);
	sched_atomic_store(&scheduler->output_failure_event, 0);
	sched_atomic_store(&scheduler->user_stop_latched, 0);
	subsplash_client_set_sync_enabled(&scheduler->api, true);

	if (pthread_create(&scheduler->thread, NULL, scheduler_thread_func, scheduler) != 0) {
		sched_atomic_store(&scheduler->running, 0);
		subsplash_client_set_sync_enabled(&scheduler->api, false);
		obs_log(LOG_ERROR, "Failed to create scheduler thread");
		return false;
	}

	return true;
}

void scheduler_stop(scheduler_t *scheduler)
{
	if (!sched_atomic_load(&scheduler->running))
		return;

	pthread_mutex_lock(&scheduler->stop_mutex);
	scheduler->stop_requested = true;
	pthread_cond_signal(&scheduler->stop_cond);
	pthread_mutex_unlock(&scheduler->stop_mutex);

	/* Abort any in-flight network request so the join below returns
	 * promptly instead of waiting out the request's timeout. */
	subsplash_client_abort(&scheduler->api);

	pthread_join(scheduler->thread, NULL);
	sched_atomic_store(&scheduler->running, 0);
	subsplash_client_set_sync_enabled(&scheduler->api, false);

	/* Clear the published next-poll time so a stopped scheduler doesn't
	 * report a stale countdown. Safe after the join (worker is gone); taken
	 * under the lock since the UI thread reads it via the accessor. */
	pthread_mutex_lock(&scheduler->lock);
	scheduler->next_poll_epoch = 0;
	pthread_mutex_unlock(&scheduler->lock);

	subsplash_client_destroy(&scheduler->api);
}

void scheduler_destroy(scheduler_t *scheduler)
{
	if (sched_atomic_load(&scheduler->running))
		scheduler_stop(scheduler);

	pthread_mutex_destroy(&scheduler->lock);
	pthread_mutex_destroy(&scheduler->stop_mutex);
	pthread_cond_destroy(&scheduler->stop_cond);
}

long scheduler_consume_action(scheduler_t *scheduler)
{
	long action = sched_atomic_exchange(&scheduler->action, SCHED_ACTION_NONE);

	/*
	 * A user stop cancels a start, restart, or transition queued just
	 * before it. The action is still consumed so it cannot fire on a later
	 * tick.
	 */
	if (sched_atomic_load(&scheduler->user_stop_latched) &&
	    (action == SCHED_ACTION_START || action == SCHED_ACTION_RESTART || action == SCHED_ACTION_TRANSITION))
		return SCHED_ACTION_NONE;

	return action;
}

bool scheduler_user_stop_latched(scheduler_t *scheduler)
{
	return sched_atomic_load(&scheduler->user_stop_latched) != 0;
}

/*
 * Classify an OBS output stop. A stop Sync requested is not a user stop.
 * Any other stop is a user stop on success and a failure otherwise.
 */
sched_output_stop_t scheduler_classify_output_stop(bool sync_stop_requested, bool output_success)
{
	if (sync_stop_requested)
		return SCHED_OUTPUT_STOP_SYNC;
	if (output_success)
		return SCHED_OUTPUT_STOP_USER;
	return SCHED_OUTPUT_STOP_FAILURE;
}

void scheduler_wake(scheduler_t *scheduler)
{
	pthread_mutex_lock(&scheduler->stop_mutex);
	pthread_cond_signal(&scheduler->stop_cond);
	pthread_mutex_unlock(&scheduler->stop_mutex);
}

/*
 * Record an OBS output stop that Sync did not request. The poll thread
 * drains the event and decides whether it is a user stop or a failure.
 */
void scheduler_note_user_stop(scheduler_t *scheduler)
{
	sched_atomic_store(&scheduler->user_stop_latched, 1);
	sched_atomic_store(&scheduler->user_stop_event, 1);
	scheduler_wake(scheduler);
}

void scheduler_note_output_failure(scheduler_t *scheduler)
{
	sched_atomic_store(&scheduler->output_failure_event, 1);
	scheduler_wake(scheduler);
}

/* Output retry delay: 20s, 40s, 80s, then 120s for each later failure. */
int compute_output_retry_delay(int retry_count)
{
	int delay = SCHED_OUTPUT_RETRY_SEC;

	for (int i = 0; i < retry_count && delay < SCHED_OUTPUT_RETRY_MAX_SEC; i++)
		delay *= 2;
	if (delay > SCHED_OUTPUT_RETRY_MAX_SEC)
		delay = SCHED_OUTPUT_RETRY_MAX_SEC;
	return delay;
}

/* ------------------------------------------------------------------ */
/* Adaptive poll interval: tightens as the next event approaches.     */
/* ------------------------------------------------------------------ */

int compute_poll_interval(const scheduler_t *scheduler)
{
	time_t now = time(NULL);
	int interval;

	if (scheduler->cached_start_epoch <= 0) {
		interval = SCHED_POLL_IDLE_SEC;
	} else {
		time_t trigger = scheduler->cached_start_epoch - start_lead_sec(scheduler) + SCHED_START_OFFSET_SEC;
		long secs_to_event = (long)(trigger - now);

		if (secs_to_event <= 0) {
			interval = SCHED_POLL_MIN_SEC;
		} else {
			interval = (int)(secs_to_event / 10);

			if (interval < SCHED_POLL_MIN_SEC)
				interval = SCHED_POLL_MIN_SEC;
			if (interval > SCHED_POLL_IDLE_SEC)
				interval = SCHED_POLL_IDLE_SEC;

			/* Jitter: add 0-25% to spread synchronized polls across
			 * customers whose broadcasts start at the same time. */
			int jitter = rand() % (interval / 4 + 1);
			interval += jitter;

			/* Wake exactly at the trigger point instead of overshooting. */
			if (secs_to_event < interval)
				interval = (int)secs_to_event;
		}
	}

	/*
	 * If we started a stream that hasn't stopped yet, make sure we wake
	 * in time to fire the STOP at end + stop lag. Once a broadcast ends it
	 * drops from the upcoming list, which clears cached_start_epoch and
	 * would otherwise idle the poll loop at 5-minute intervals -- delaying
	 * the stop well past end + lag. Clamp the wait so the loop wakes
	 * exactly at the stop trigger regardless of the start-based interval
	 * above.
	 */
	if (scheduler->acted_started && !scheduler->acted_stopped && scheduler->cached_end_epoch > 0) {
		time_t trigger_stop = scheduler->cached_end_epoch + stop_lag_sec(scheduler);
		long secs_to_stop = (long)(trigger_stop - now);

		if (secs_to_stop <= 0) {
			/* Past due: poll promptly to fire the pending stop. */
			if (interval > SCHED_POLL_MIN_SEC)
				interval = SCHED_POLL_MIN_SEC;
		} else if (secs_to_stop < interval) {
			interval = (int)secs_to_stop;
		}
	}

	/*
	 * Wake in time for a scheduled output retry so the stream restarts
	 * close to SCHED_OUTPUT_RETRY_SEC after the failure.
	 */
	if (scheduler->output_retry_pending && !scheduler->user_stopped && scheduler->acted_started &&
	    !scheduler->acted_stopped && !scheduler->broadcast_live) {
		long secs_to_retry = (long)(scheduler->output_retry_at - now);

		if (secs_to_retry <= 0) {
			if (interval > 1)
				interval = 1;
		} else if (secs_to_retry < interval) {
			interval = (int)secs_to_retry;
		}
	}

	/*
	 * Wake in time for the watchdog deadline so a stream that never
	 * reaches live is restarted close to SCHED_WATCHDOG_SEC after start.
	 * A pending output retry holds the watchdog, and the retry clamp
	 * above sets the wake time.
	 */
	if (scheduler->watchdog_deadline > 0 && !scheduler->watchdog_gave_up && scheduler->acted_started &&
	    !scheduler->acted_stopped && !scheduler->output_retry_pending) {
		long secs_to_watchdog = (long)(scheduler->watchdog_deadline - now);

		if (secs_to_watchdog <= 0) {
			if (interval > 1)
				interval = 1;
		} else if (secs_to_watchdog < interval) {
			interval = (int)secs_to_watchdog;
		}
	}

	/* A held START is signaled again once the runner takes the queued action. */
	if (scheduler->start_held && interval > 1)
		interval = 1;

	return interval;
}

void scheduler_get_status(scheduler_t *scheduler, char *status, size_t status_len, char *next_broadcast,
			  size_t next_broadcast_len, char *last_activity, size_t last_activity_len)
{
	pthread_mutex_lock(&scheduler->lock);
	if (status && status_len > 0)
		snprintf(status, status_len, "%s", scheduler->status_text);
	if (next_broadcast && next_broadcast_len > 0)
		snprintf(next_broadcast, next_broadcast_len, "%s", scheduler->next_broadcast_info);
	if (last_activity && last_activity_len > 0)
		snprintf(last_activity, last_activity_len, "%s", scheduler->last_activity);
	pthread_mutex_unlock(&scheduler->lock);
}

time_t scheduler_get_next_poll_epoch(scheduler_t *scheduler)
{
	pthread_mutex_lock(&scheduler->lock);
	time_t epoch = scheduler->next_poll_epoch;
	pthread_mutex_unlock(&scheduler->lock);
	return epoch;
}

/* ------------------------------------------------------------------ */
/* Thread entry point                                                 */
/* ------------------------------------------------------------------ */

static void *scheduler_thread_func(void *arg)
{
	scheduler_t *scheduler = (scheduler_t *)arg;

	obs_log(LOG_INFO, "Scheduler thread started");

	/* Poll immediately on startup for crash recovery. */
	scheduler_poll_once(scheduler);

	/* First poll finished: the UI can now show a confirmed connection state
	 * (or the poll's error) instead of a pending "connecting" one. */
	sched_atomic_store(&scheduler->first_poll_done, 1);

	while (!scheduler->stop_requested) {
		int wait_sec = compute_poll_interval(scheduler);

		if (scheduler->consecutive_failures > 0) {
			int backoff_sec = compute_backoff_sec(scheduler->consecutive_failures);
			if (backoff_sec > wait_sec)
				wait_sec = backoff_sec;
		}

		/* Publish the next-poll time (post-backoff) for the dock's
		 * "Next refresh" countdown. */
		pthread_mutex_lock(&scheduler->lock);
		scheduler->next_poll_epoch = time(NULL) + wait_sec;
		pthread_mutex_unlock(&scheduler->lock);

		struct timespec ts;
#if defined(_WIN32)
		timespec_get(&ts, TIME_UTC);
#else
		clock_gettime(CLOCK_REALTIME, &ts);
#endif
		ts.tv_sec += wait_sec;

		/* Check stop_requested under the mutex so a stop signaled just
		 * before the wait is not missed. */
		pthread_mutex_lock(&scheduler->stop_mutex);
		if (!scheduler->stop_requested)
			pthread_cond_timedwait(&scheduler->stop_cond, &scheduler->stop_mutex, &ts);
		pthread_mutex_unlock(&scheduler->stop_mutex);

		if (scheduler->stop_requested)
			break;

		scheduler_poll_once(scheduler);
	}

	obs_log(LOG_INFO, "Scheduler thread stopped");
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Format a UTC epoch as a local-time string for the UI.              */
/* ------------------------------------------------------------------ */

static void format_local_time(time_t epoch, char *buf, size_t buf_size)
{
	struct tm local_time;
#if defined(_WIN32)
	localtime_s(&local_time, &epoch);
#else
	localtime_r(&epoch, &local_time);
#endif
	strftime(buf, buf_size, "%Y-%m-%d %H:%M", &local_time);
}

/* ------------------------------------------------------------------ */
/* Helper: update UI status strings under the lock.                   */
/* ------------------------------------------------------------------ */

static void set_status(scheduler_t *scheduler, const char *status, const char *broadcast_info)
{
	char time_str[16];
	time_t now = time(NULL);
	struct tm local_time;
#if defined(_WIN32)
	localtime_s(&local_time, &now);
#else
	localtime_r(&now, &local_time);
#endif
	strftime(time_str, sizeof(time_str), "%H:%M:%S", &local_time);

	pthread_mutex_lock(&scheduler->lock);
	snprintf(scheduler->status_text, sizeof(scheduler->status_text), "%s", status);
	if (broadcast_info) {
		snprintf(scheduler->next_broadcast_info, sizeof(scheduler->next_broadcast_info), "%s", broadcast_info);
	}
	snprintf(scheduler->last_activity, sizeof(scheduler->last_activity), "[%s] %s", time_str, status);
	pthread_mutex_unlock(&scheduler->lock);
}

/*
 * Update the status line without replacing Last Event, so a restart,
 * retry, or stop stays visible across routine polls. Last Event is still
 * set when it is empty.
 */
static void set_status_keep_activity(scheduler_t *scheduler, const char *status, const char *broadcast_info)
{
	pthread_mutex_lock(&scheduler->lock);
	bool has_activity = scheduler->last_activity[0] != '\0';
	pthread_mutex_unlock(&scheduler->lock);

	if (!has_activity) {
		set_status(scheduler, status, broadcast_info);
		return;
	}

	pthread_mutex_lock(&scheduler->lock);
	snprintf(scheduler->status_text, sizeof(scheduler->status_text), "%s", status);
	if (broadcast_info) {
		snprintf(scheduler->next_broadcast_info, sizeof(scheduler->next_broadcast_info), "%s", broadcast_info);
	}
	pthread_mutex_unlock(&scheduler->lock);
}

/* ------------------------------------------------------------------ */
/* Check the cached end time as a safety net when the API might be    */
/* unreachable or the broadcast has dropped from list results.        */
/* ------------------------------------------------------------------ */

static void check_cached_stop(scheduler_t *scheduler, time_t now)
{
	if (scheduler->cached_end_epoch <= 0)
		return;
	if (scheduler->acted_stopped)
		return;

	time_t trigger_stop = scheduler->cached_end_epoch + stop_lag_sec(scheduler);

	if (now >= trigger_stop) {
		obs_log(LOG_INFO, "Signaling STOP from cached end time for broadcast %s",
			scheduler->acted_broadcast_id);
		sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
		scheduler->acted_stopped = true;
		scheduler->watchdog_gave_up = false;
		scheduler->output_retry_pending = false;
	}
}

/* ------------------------------------------------------------------ */
/* Watchdog and output-retry decisions                                */
/* ------------------------------------------------------------------ */

/* A restart now would start the stream after the scheduled stop. */
static bool restart_ends_after_stop(const scheduler_t *scheduler, time_t now)
{
	if (scheduler->cached_end_epoch <= 0)
		return false;
	return now + SCHED_RESTART_DELAY_SEC >= scheduler->cached_end_epoch + stop_lag_sec(scheduler);
}

/*
 * The watchdog waits while an output retry is pending. The retry restarts
 * the stream and gives it a full watchdog window.
 */
static bool watchdog_restart_due(const scheduler_t *scheduler, bool is_scheduled, bool simulated, time_t now)
{
	if (scheduler->watchdog_deadline <= 0 || scheduler->output_retry_pending)
		return false;
	if (!is_scheduled || simulated)
		return false;
	if (!scheduler->acted_started || scheduler->acted_stopped)
		return false;
	if (scheduler->watchdog_restarts >= SCHED_WATCHDOG_MAX_RESTARTS)
		return false;
	if (restart_ends_after_stop(scheduler, now))
		return false;
	return now >= scheduler->watchdog_deadline;
}

static bool watchdog_give_up_due(const scheduler_t *scheduler, bool is_scheduled, bool simulated, time_t now)
{
	if (scheduler->watchdog_deadline <= 0 || scheduler->output_retry_pending)
		return false;
	if (!is_scheduled || simulated)
		return false;
	if (!scheduler->acted_started || scheduler->acted_stopped)
		return false;
	if (scheduler->watchdog_restarts < SCHED_WATCHDOG_MAX_RESTARTS && !restart_ends_after_stop(scheduler, now))
		return false;
	return now >= scheduler->watchdog_deadline;
}

static bool output_retry_due(const scheduler_t *scheduler, time_t now)
{
	if (!scheduler->output_retry_pending)
		return false;
	if (scheduler->user_stopped)
		return false;
	if (!scheduler->acted_started || scheduler->acted_stopped)
		return false;
	if (scheduler->broadcast_live)
		return false;
	if (scheduler->cached_end_epoch > 0 && now >= scheduler->cached_end_epoch + stop_lag_sec(scheduler))
		return false;
	return now >= scheduler->output_retry_at;
}

/*
 * Drain OBS output-stop events. A successful stop Sync did not request is a
 * user stop; a failed one schedules an output retry. Returns true when a
 * status was set so the caller does not overwrite it with "Monitoring".
 */
static bool scheduler_process_events(scheduler_t *scheduler)
{
	bool status_set = false;

	if (sched_atomic_exchange(&scheduler->user_stop_event, 0)) {
		if (scheduler->acted_started && !scheduler->acted_stopped) {
			scheduler->user_stopped = true;
			scheduler->acted_stopped = true;
			scheduler->watchdog_deadline = 0;
			scheduler->watchdog_gave_up = false;
			scheduler->output_retry_pending = false;
			obs_log(LOG_INFO, "User stopped the stream; watchdog and retry disabled for broadcast %s",
				scheduler->acted_broadcast_id);
			set_status(scheduler, "Stopped by user", NULL);
			status_set = true;
		} else if (scheduler->transition_restart && !scheduler->acted_started) {
			/*
			 * A stop during a transition is a stop of the new
			 * broadcast, so Sync never starts it. The latch stays
			 * set and cancels the pending restart.
			 */
			sched_atomic_store(&scheduler->user_stop_latched, 1);
			scheduler->user_stopped = true;
			scheduler->acted_started = true;
			scheduler->acted_stopped = true;
			scheduler->transition_restart = false;
			obs_log(LOG_INFO, "User stopped the stream during a transition; broadcast %s will not start",
				scheduler->acted_broadcast_id);
			set_status(scheduler, "Stopped by user", NULL);
			status_set = true;
		} else {
			/*
			 * The stop was not for a stream Sync started for the
			 * current broadcast, so it must not block a later START.
			 */
			sched_atomic_store(&scheduler->user_stop_latched, 0);
		}
	}

	if (sched_atomic_exchange(&scheduler->output_failure_event, 0)) {
		if (!scheduler->user_stopped && scheduler->acted_started && !scheduler->acted_stopped) {
			int delay = compute_output_retry_delay(scheduler->output_retry_count);
			scheduler->output_retry_count++;
			scheduler->output_retry_pending = true;
			scheduler->output_retry_at = time(NULL) + delay;
			obs_log(LOG_WARNING, "OBS output failed; retrying stream in %ds", delay);
			char retry_status[96];
			snprintf(retry_status, sizeof(retry_status),
				 "Output failed — retrying in %ds (turn off Sync to cancel)", delay);
			set_status(scheduler, retry_status, NULL);
			status_set = true;
		}
	}

	return status_set;
}

/* ------------------------------------------------------------------ */
/* Core poll logic                                                    */
/* ------------------------------------------------------------------ */

/*
 * Queue a START unless a STOP, RESTART, or TRANSITION is queued. The runner
 * must take that action first, or OBS never stops and reconnects. Returns
 * false when the START is held; the caller then keeps its state so the next
 * poll signals START again.
 */
static bool signal_start(scheduler_t *scheduler)
{
	if (sched_atomic_cas(&scheduler->action, SCHED_ACTION_NONE, SCHED_ACTION_START) ||
	    sched_atomic_cas(&scheduler->action, SCHED_ACTION_START, SCHED_ACTION_START))
		return true;

	scheduler->start_held = true;
	obs_log(LOG_INFO, "Holding START for broadcast %s until the queued action is taken",
		scheduler->acted_broadcast_id);
	return false;
}

/*
 * Signal START for a due output retry. Returns false and signals nothing
 * when a STOP is already queued for the broadcast, or when the START is
 * held. A held retry stays pending.
 */
static bool fire_output_retry(scheduler_t *scheduler)
{
	if (scheduler->acted_stopped) {
		scheduler->output_retry_pending = false;
		return false;
	}

	if (!signal_start(scheduler))
		return false;

	scheduler->output_retry_pending = false;

	/*
	 * The retried connection needs a full watchdog window before the
	 * watchdog can restart it.
	 */
	if (scheduler->watchdog_deadline > 0 && !scheduler->watchdog_gave_up)
		scheduler->watchdog_deadline = time(NULL) + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC;

	obs_log(LOG_INFO, "Retrying stream start for broadcast %s", scheduler->acted_broadcast_id);
	set_status(scheduler, "Retrying stream start", NULL);
	return true;
}

/*
 * Withdraw a START the runner has not consumed when the broadcast turned
 * simulated-live. A transition holds its START until the restart delay ends.
 */
static void withdraw_simulated_start(scheduler_t *scheduler, const subsplash_broadcast_t *broadcast)
{
	if (!broadcast->simulated_live || !scheduler->acted_started || scheduler->acted_stopped)
		return;
	if (!sched_atomic_cas(&scheduler->action, SCHED_ACTION_START, SCHED_ACTION_NONE))
		return;

	obs_log(LOG_INFO, "Withdrawing START for simulated-live broadcast %s", broadcast->id);
	scheduler->acted_stopped = true;
	scheduler->watchdog_deadline = 0;
	scheduler->output_retry_pending = false;
}

/*
 * The watchdog window starts at `base`, or at the earliest start the action
 * runner allows after the last stop when that is later.
 */
static time_t watchdog_arm_from(scheduler_t *scheduler, time_t base)
{
	pthread_mutex_lock(&scheduler->lock);
	time_t last_stop = scheduler->last_stop_epoch;
	pthread_mutex_unlock(&scheduler->lock);

	if (last_stop > 0 && last_stop + SCHED_RESTART_DELAY_SEC > base)
		return last_stop + SCHED_RESTART_DELAY_SEC;
	return base;
}

/*
 * Fail open during an API outage: start the new broadcast of a transition
 * from fresh cached data when that broadcast should stream now.
 */
static bool start_transition_from_cache(scheduler_t *scheduler, time_t now)
{
	if (!scheduler->transition_restart || scheduler->acted_started || scheduler->acted_stopped)
		return false;
	if (scheduler->user_stopped || sched_atomic_load(&scheduler->user_stop_latched))
		return false;
	if (scheduler->last_fetch_ok_epoch <= 0 ||
	    now - scheduler->last_fetch_ok_epoch > SCHED_TRANSITION_FAILOPEN_MAX_AGE_SEC)
		return false;
	if (!(scheduler->cached_scheduled || scheduler->cached_live) || scheduler->cached_simulated_live)
		return false;

	time_t trigger_start = scheduler->cached_start_epoch - start_lead_sec(scheduler) + SCHED_START_OFFSET_SEC;
	if (now < trigger_start || now >= scheduler->cached_end_epoch)
		return false;
	if (!signal_start(scheduler))
		return false;

	obs_log(LOG_INFO, "API unavailable; starting broadcast %s from cached data after transition",
		scheduler->acted_broadcast_id);
	if (!scheduler->cached_live) {
		time_t arm_from = now > scheduler->cached_start_epoch ? now : scheduler->cached_start_epoch;
		scheduler->watchdog_deadline =
			watchdog_arm_from(scheduler, arm_from + SCHED_RESTART_DELAY_SEC) + SCHED_WATCHDOG_SEC;
		scheduler->watchdog_restarts = 0;
	}
	scheduler->transition_restart = false;
	scheduler->acted_started = true;
	set_status(scheduler, "API unavailable — starting broadcast from cached data", NULL);
	return true;
}

static void scheduler_poll_once(scheduler_t *scheduler)
{
	scheduler->start_held = false;

	bool event_status = scheduler_process_events(scheduler);
	bool retry_due = output_retry_due(scheduler, time(NULL));

	subsplash_broadcast_t broadcast;
	int fetch_result = subsplash_client_fetch_broadcasts(&scheduler->api, &broadcast);

	if (fetch_result == SUBSPLASH_FETCH_AUTH_ERROR) {
		scheduler->consecutive_failures++;
		obs_log(LOG_WARNING, "subsplash: not authorized (attempt %d), backing off",
			scheduler->consecutive_failures);

		/*
		 * Failure-open: keep existing state and check cached
		 * end time so STOP still fires if scheduled.
		 */
		check_cached_stop(scheduler, time(NULL));
		if (retry_due && fire_output_retry(scheduler))
			return;
		if (start_transition_from_cache(scheduler, time(NULL)))
			return;
		set_status_keep_activity(scheduler, "Not authorized — check your App Key",
					 "Check your client role and App Key");
		return;
	}

	if (fetch_result == SUBSPLASH_FETCH_API_ERROR) {
		scheduler->consecutive_failures++;
		obs_log(LOG_WARNING, "subsplash: API error (attempt %d), backing off", scheduler->consecutive_failures);

		/*
		 * Failure-open: keep existing state and check cached
		 * end time so STOP still fires if scheduled.
		 */
		check_cached_stop(scheduler, time(NULL));
		if (retry_due && fire_output_retry(scheduler))
			return;
		if (start_transition_from_cache(scheduler, time(NULL)))
			return;
		set_status_keep_activity(scheduler, "Connection problem — check your internet (retrying)", NULL);
		return;
	}

	scheduler->consecutive_failures = 0;

	if (fetch_result == SUBSPLASH_FETCH_NO_DATA || !broadcast.valid) {
		bool retry_blocked = false;

		/* The tracked broadcast is no longer listed, so its cache is stale. */
		scheduler->last_fetch_ok_epoch = 0;

		/*
		 * No broadcasts in the window. If we were tracking one,
		 * use GetOne to confirm its final status before giving up.
		 */
		if (scheduler->acted_broadcast_id[0] != '\0' && !scheduler->acted_stopped) {
			subsplash_broadcast_t tracked;
			int by_id_result =
				subsplash_client_fetch_by_id(&scheduler->api, scheduler->acted_broadcast_id, &tracked);

			if (by_id_result == SUBSPLASH_FETCH_OK && tracked.valid) {
				withdraw_simulated_start(scheduler, &tracked);

				bool is_terminal = strcmp(tracked.status, "ended") == 0 ||
						   strcmp(tracked.status, "never-happened") == 0 ||
						   strcmp(tracked.status, "on-demand") == 0;
				bool is_live = strcmp(tracked.status, "live") == 0;

				if (is_terminal && !tracked.simulated_live && scheduler->acted_started) {
					obs_log(LOG_INFO, "Signaling STOP: tracked broadcast %s is now %s", tracked.id,
						tracked.status);
					sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
					scheduler->acted_stopped = true;
					scheduler->watchdog_gave_up = false;
					scheduler->output_retry_pending = false;
				}
				if (is_terminal || is_live)
					retry_blocked = true;
			} else if (by_id_result == SUBSPLASH_FETCH_NOT_FOUND) {
				/*
				 * A definitive 404 means the tracked broadcast was
				 * deleted in Subsplash. Stop the stream we started
				 * instead of waiting out the cached end time. This is
				 * distinct from transient API errors, which stay
				 * failure-open above.
				 */
				retry_blocked = true;
				if (scheduler->acted_started) {
					obs_log(LOG_INFO, "Signaling STOP: tracked broadcast %s was deleted",
						scheduler->acted_broadcast_id);
					sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
					scheduler->acted_stopped = true;
					scheduler->watchdog_gave_up = false;
					scheduler->output_retry_pending = false;
				}
			}

			check_cached_stop(scheduler, time(NULL));
		}

		if (retry_due) {
			if (retry_blocked)
				scheduler->output_retry_pending = false;
			else if (fire_output_retry(scheduler))
				return;
		}

		scheduler->cached_start_epoch = 0;
		set_status(scheduler, "No upcoming broadcasts", "");
		return;
	}

	time_t now = time(NULL);
	time_t trigger_start = broadcast.start_epoch - start_lead_sec(scheduler) + SCHED_START_OFFSET_SEC;
	time_t trigger_stop = broadcast.end_epoch + stop_lag_sec(scheduler);

	bool is_scheduled = strcmp(broadcast.status, "scheduled") == 0;
	bool is_live = strcmp(broadcast.status, "live") == 0;
	bool is_terminal = strcmp(broadcast.status, "ended") == 0 || strcmp(broadcast.status, "never-happened") == 0 ||
			   strcmp(broadcast.status, "on-demand") == 0;

	scheduler->last_fetch_ok_epoch = now;
	scheduler->cached_scheduled = is_scheduled;
	scheduler->cached_live = is_live;
	scheduler->cached_simulated_live = broadcast.simulated_live;

	/*
	 * A due output retry is stale once the tracked broadcast is live,
	 * terminal, or replaced by a different broadcast. Clear it instead of
	 * starting a stream that no longer needs to run.
	 */
	if (retry_due) {
		bool same_broadcast = strcmp(scheduler->acted_broadcast_id, broadcast.id) == 0;

		if (!same_broadcast || is_live || is_terminal)
			scheduler->output_retry_pending = false;
		else if (fire_output_retry(scheduler))
			return;
	}

	/* Track a new broadcast when the ID changes. */
	if (strcmp(scheduler->acted_broadcast_id, broadcast.id) != 0) {
		bool transition = false;

		/* A new broadcast clears the user-stop latch. */
		sched_atomic_store(&scheduler->user_stop_latched, 0);

		/*
		 * If we started streaming for the previous broadcast but
		 * never stopped, the previous broadcast has dropped from the
		 * results (its end time passed). Only treat this as a
		 * back-to-back RESTART when the next broadcast is actually
		 * imminent -- within its own start-lead window. Otherwise the
		 * previous broadcast simply ended and the next event is in the
		 * future, so we fire a normal STOP instead of restarting into
		 * a far-future broadcast.
		 */
		if (scheduler->acted_started && !scheduler->acted_stopped) {
			time_t next_trigger_start = broadcast.start_epoch - start_lead_sec(scheduler);

			if (now >= next_trigger_start) {
				/*
				 * Genuine back-to-back: signal TRANSITION so the
				 * old session is closed before we connect for
				 * the new event. The new broadcast streams only
				 * after its own START. Return below so the
				 * TRANSITION isn't overwritten by that START in
				 * the same poll cycle.
				 */
				obs_log(LOG_INFO,
					"Broadcast transition: %s -> %s, "
					"signaling TRANSITION",
					scheduler->acted_broadcast_id, broadcast.id);
				sched_atomic_exchange(&scheduler->action, SCHED_ACTION_TRANSITION);
				transition = true;
			} else {
				/*
				 * Previous broadcast ended; next broadcast is not
				 * imminent. Stop the ended broadcast instead of
				 * restarting. We fall through to retrack the new
				 * broadcast for its future start window -- it is
				 * outside its start/stop windows, so neither a
				 * START nor a STOP fires for it this cycle and the
				 * STOP above is preserved.
				 */
				obs_log(LOG_INFO,
					"Broadcast %s ended; next broadcast %s is not "
					"imminent, signaling STOP",
					scheduler->acted_broadcast_id, broadcast.id);
				sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
			}
		}

		scheduler->acted_started = false;
		scheduler->acted_stopped = false;
		scheduler->watchdog_deadline = 0;
		scheduler->watchdog_restarts = 0;
		scheduler->watchdog_gave_up = false;
		scheduler->transition_restart = transition;
		scheduler->output_retry_pending = false;
		scheduler->output_retry_count = 0;
		scheduler->user_stopped = false;
		scheduler->broadcast_live = false;
		snprintf(scheduler->acted_broadcast_id, sizeof(scheduler->acted_broadcast_id), "%s", broadcast.id);
		scheduler->cached_start_epoch = broadcast.start_epoch;
		scheduler->cached_end_epoch = broadcast.end_epoch;
		obs_log(LOG_INFO, "Now tracking broadcast %s", broadcast.id);

		if (transition) {
			char start_local[32], end_local[32];
			format_local_time(broadcast.start_epoch, start_local, sizeof(start_local));
			format_local_time(broadcast.end_epoch, end_local, sizeof(end_local));
			char broadcast_info[256];
			snprintf(broadcast_info, sizeof(broadcast_info), "%s to %s [%s]%s", start_local, end_local,
				 broadcast.status, broadcast.simulated_live ? " (simulated)" : "");
			set_status(scheduler, "Transitioning", broadcast_info);
			return;
		}
	}

	scheduler->cached_start_epoch = broadcast.start_epoch;
	scheduler->cached_end_epoch = broadcast.end_epoch;

	/*
	 * A live broadcast needs no watchdog or output retry. Disarm both so
	 * a stream that goes live on the first try gets no extra stop or
	 * restart.
	 */
	if (is_live) {
		if (scheduler->watchdog_deadline > 0)
			obs_log(LOG_INFO, "Broadcast %s is live; watchdog disarmed", broadcast.id);
		scheduler->watchdog_deadline = 0;
		scheduler->watchdog_restarts = 0;
		scheduler->watchdog_gave_up = false;
		scheduler->broadcast_live = true;
		scheduler->output_retry_pending = false;
		scheduler->output_retry_count = 0;
	} else {
		scheduler->broadcast_live = false;
	}

	withdraw_simulated_start(scheduler, &broadcast);

	/*
	 * A transition ends when the new broadcast moves out of its start
	 * window. Its later START is a normal start.
	 */
	if (scheduler->transition_restart && !scheduler->acted_started &&
	    now < broadcast.start_epoch - start_lead_sec(scheduler))
		scheduler->transition_restart = false;

	/*
	 * Early termination: broadcast was canceled or ended before the
	 * scheduled end time.
	 */
	if (is_terminal && scheduler->acted_started && !scheduler->acted_stopped) {
		if (!broadcast.simulated_live) {
			obs_log(LOG_INFO, "Signaling STOP: broadcast %s status is %s", broadcast.id, broadcast.status);
			sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
		}
		scheduler->acted_stopped = true;
		scheduler->watchdog_gave_up = false;
		scheduler->output_retry_pending = false;
	}

	/*
	 * START: trigger when the broadcast is scheduled (or live for crash
	 * recovery) and we're within the start window.
	 */
	if ((is_scheduled || is_live) && !scheduler->acted_started && now >= trigger_start &&
	    now < broadcast.end_epoch) {
		if (broadcast.simulated_live) {
			obs_log(LOG_INFO, "Skipping START for simulated-live broadcast %s", broadcast.id);
			/*
			 * We will never stream a simulated-live broadcast, so mark
			 * it fully handled. This prevents the broadcast-transition
			 * path from treating it as an in-progress stream and
			 * signaling a spurious RESTART (which would start OBS) when
			 * the next broadcast appears.
			 */
			scheduler->acted_stopped = true;
			scheduler->acted_started = true;
		} else if (signal_start(scheduler)) {
			obs_log(LOG_INFO, "Signaling START for broadcast %s", broadcast.id);
			if (!is_live) {
				time_t arm_from = now > broadcast.start_epoch ? now : broadcast.start_epoch;
				if (scheduler->transition_restart)
					arm_from += SCHED_RESTART_DELAY_SEC;
				scheduler->watchdog_deadline =
					watchdog_arm_from(scheduler, arm_from) + SCHED_WATCHDOG_SEC;
				scheduler->watchdog_restarts = 0;
			}
			scheduler->transition_restart = false;
			scheduler->acted_started = true;
		}
	}

	/*
	 * STOP: primary time-based signal. Fires when the scheduled end
	 * time (plus lag) has passed, regardless of broadcast status.
	 */
	if ((is_scheduled || is_live) && !scheduler->acted_stopped && now >= trigger_stop) {
		if (broadcast.simulated_live) {
			obs_log(LOG_INFO, "Skipping STOP for simulated-live broadcast %s", broadcast.id);
		} else {
			sched_atomic_exchange(&scheduler->action, SCHED_ACTION_STOP);
			obs_log(LOG_INFO, "Signaling STOP for broadcast %s (end time reached)", broadcast.id);
		}
		scheduler->acted_stopped = true;
		scheduler->watchdog_gave_up = false;
		scheduler->output_retry_pending = false;
	}

	char start_local[32], end_local[32];
	format_local_time(broadcast.start_epoch, start_local, sizeof(start_local));
	format_local_time(broadcast.end_epoch, end_local, sizeof(end_local));
	char broadcast_info[256];
	snprintf(broadcast_info, sizeof(broadcast_info), "%s to %s [%s]%s", start_local, end_local, broadcast.status,
		 broadcast.simulated_live ? " (simulated)" : "");

	/*
	 * Watchdog: restart a stream that has not reached live. After the
	 * restart cap, report the failure instead of restarting again.
	 */
	if (watchdog_restart_due(scheduler, is_scheduled, broadcast.simulated_live, now)) {
		scheduler->watchdog_restarts++;
		scheduler->watchdog_deadline = now + SCHED_RESTART_DELAY_SEC + SCHED_WATCHDOG_SEC;
		scheduler->output_retry_pending = false;
		sched_atomic_exchange(&scheduler->action, SCHED_ACTION_RESTART);
		obs_log(LOG_WARNING, "Broadcast %s did not go live; restarting stream (%d/%d)", broadcast.id,
			scheduler->watchdog_restarts, SCHED_WATCHDOG_MAX_RESTARTS);
		set_status(scheduler, "Restarting — stream did not go live", broadcast_info);
		return;
	}

	if (watchdog_give_up_due(scheduler, is_scheduled, broadcast.simulated_live, now)) {
		scheduler->watchdog_deadline = 0;
		scheduler->watchdog_gave_up = true;
		obs_log(LOG_WARNING, "Broadcast %s did not go live after %d restarts; giving up", broadcast.id,
			scheduler->watchdog_restarts);
		set_status(scheduler, "Stream did not go live", broadcast_info);
		return;
	}

	/*
	 * Keep the give-up status visible until the broadcast goes live, a
	 * new broadcast is tracked, or the stream stops.
	 */
	if (scheduler->watchdog_gave_up) {
		set_status_keep_activity(scheduler, "Stream did not go live", broadcast_info);
	} else if (!event_status) {
		set_status_keep_activity(scheduler, "Monitoring", broadcast_info);
	}
}

/* ------------------------------------------------------------------ */
/* Action runner (UI thread, except sched_runner_on_output_stop)      */
/* ------------------------------------------------------------------ */

void sched_runner_init(sched_runner_t *runner)
{
	memset(runner, 0, sizeof(*runner));
}

static void runner_note_stop(sched_runner_t *runner, scheduler_t *scheduler, time_t now)
{
	runner->last_stop_time = now;
	pthread_mutex_lock(&scheduler->lock);
	scheduler->last_stop_epoch = now;
	pthread_mutex_unlock(&scheduler->lock);
}

static void runner_request_sync_stop(sched_runner_t *runner, scheduler_t *scheduler, time_t now)
{
	runner->sync_stop_time = now;
	runner_note_stop(runner, scheduler, now);
	sched_atomic_store(&runner->sync_stop_requested, 1);
}

/* A start now could overlap the teardown of the last stop. */
static bool runner_in_stop_delay(const sched_runner_t *runner, time_t now)
{
	return runner->last_stop_time > 0 && now - runner->last_stop_time < SCHED_RESTART_DELAY_SEC;
}

static void runner_clear_restart(sched_runner_t *runner)
{
	sched_atomic_store(&runner->restart_pending, 0);
	runner->restart_stream_fully_stopped = false;
	runner->restart_needs_start = false;
}

sched_runner_cmd_t sched_runner_tick(sched_runner_t *runner, scheduler_t *scheduler, time_t now, bool streaming_active)
{
	/*
	 * Turning Sync off cancels a restart and forgets a Sync stop. It keeps
	 * the last stop time, so the next start still waits the delay.
	 */
	if (!sched_atomic_load(&scheduler->running)) {
		runner_clear_restart(runner);
		sched_atomic_store(&runner->sync_stop_requested, 0);
		return SCHED_RUNNER_NONE;
	}

	/*
	 * A user stop cancels any queued start or restart and any restart
	 * delay for the current broadcast.
	 */
	if (scheduler_user_stop_latched(scheduler))
		runner_clear_restart(runner);

	/* A stop that never produced a stop signal (the stream was already
	 * stopped) must not swallow a later user stop. */
	if (sched_atomic_load(&runner->sync_stop_requested) && !streaming_active && (now - runner->sync_stop_time) > 10)
		sched_atomic_store(&runner->sync_stop_requested, 0);

	if (sched_atomic_load(&runner->restart_pending)) {
		if (!runner->restart_stream_fully_stopped)
			return SCHED_RUNNER_NONE;
		if ((now - runner->restart_stop_time) < SCHED_RESTART_DELAY_SEC || runner_in_stop_delay(runner, now))
			return SCHED_RUNNER_NONE;

		bool needs_start = runner->restart_needs_start;
		long action = scheduler_consume_action(scheduler);

		runner_clear_restart(runner);

		/*
		 * A STOP queued during the delay cancels the restart. It still
		 * stops a stream the user started during the delay.
		 */
		if (action == SCHED_ACTION_STOP) {
			if (!streaming_active)
				return SCHED_RUNNER_NONE;
			runner_request_sync_stop(runner, scheduler, now);
			return SCHED_RUNNER_STOP;
		}

		/*
		 * A transition starts only on a START (or a watchdog RESTART)
		 * for the new broadcast. A START that arrives after the delay
		 * starts the stream on its own tick.
		 */
		if (action == SCHED_ACTION_TRANSITION)
			return SCHED_RUNNER_NONE;
		if (needs_start && action != SCHED_ACTION_START && action != SCHED_ACTION_RESTART)
			return SCHED_RUNNER_NONE;
		return SCHED_RUNNER_START_AFTER_RESTART;
	}

	/*
	 * Leave a START queued until the delay after the last stop ends. A
	 * queued STOP, RESTART, or TRANSITION is taken now; the poll never
	 * replaces one of those with a START.
	 */
	if (runner_in_stop_delay(runner, now)) {
		long queued = sched_atomic_load(&scheduler->action);

		if (queued == SCHED_ACTION_NONE || queued == SCHED_ACTION_START)
			return SCHED_RUNNER_NONE;
	}

	long action = scheduler_consume_action(scheduler);
	if (action == SCHED_ACTION_START)
		return SCHED_RUNNER_START;

	if (action == SCHED_ACTION_STOP) {
		runner_request_sync_stop(runner, scheduler, now);
		return SCHED_RUNNER_STOP;
	}

	if (action == SCHED_ACTION_RESTART || action == SCHED_ACTION_TRANSITION) {
		runner->restart_stop_time = now;
		runner->restart_needs_start = action == SCHED_ACTION_TRANSITION;
		sched_atomic_store(&runner->restart_pending, 1);
		if (streaming_active) {
			runner->restart_stream_fully_stopped = false;
			runner_request_sync_stop(runner, scheduler, now);
			return SCHED_RUNNER_STOP_FOR_RESTART;
		}
		/* The output already stopped (for example after a failed start),
		 * so no STREAMING_STOPPED event will arrive. */
		runner->restart_stream_fully_stopped = true;
		return SCHED_RUNNER_RESTART_WAIT;
	}

	return SCHED_RUNNER_NONE;
}

/*
 * Handle OBS_FRONTEND_EVENT_STREAMING_STOPPED, with Sync on or off. Records
 * the stop for the start delay. Returns true when the event starts the
 * restart delay.
 */
bool sched_runner_on_streaming_stopped(sched_runner_t *runner, scheduler_t *scheduler, time_t now)
{
	runner_note_stop(runner, scheduler, now);

	if (!sched_atomic_load(&runner->restart_pending))
		return false;

	runner->restart_stream_fully_stopped = true;
	runner->restart_stop_time = now;
	return true;
}

/*
 * Handle an OBS output stop. Runs on the OBS output thread. A stop Sync
 * requested (STOP or RESTART) is not a user stop and schedules no retry.
 * A successful stop is a user stop. A failure schedules an output retry,
 * unless a restart is pending, because the restart starts the stream.
 */
sched_output_stop_t sched_runner_on_output_stop(sched_runner_t *runner, scheduler_t *scheduler, bool output_success)
{
	if (!sched_atomic_load(&scheduler->running))
		return SCHED_OUTPUT_STOP_IGNORE;

	bool sync_stop = sched_atomic_exchange(&runner->sync_stop_requested, 0) != 0;
	sched_output_stop_t kind = scheduler_classify_output_stop(sync_stop, output_success);

	if (kind == SCHED_OUTPUT_STOP_USER) {
		scheduler_note_user_stop(scheduler);
	} else if (kind == SCHED_OUTPUT_STOP_FAILURE) {
		if (sched_atomic_load(&runner->restart_pending))
			return SCHED_OUTPUT_STOP_FAILURE_IN_RESTART;
		scheduler_note_output_failure(scheduler);
	}

	return kind;
}
