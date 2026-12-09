#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "subsplash-api.h"
#include <pthread.h>
#include <stdbool.h>

#define SCHED_ACTION_NONE    0
#define SCHED_ACTION_START   1
#define SCHED_ACTION_STOP    2
#define SCHED_ACTION_RESTART 3
/*
 * Stop for a broadcast transition and wait out the restart delay. Unlike
 * RESTART, it never starts the stream by itself: the poll signals START for
 * the new broadcast once that broadcast should stream.
 */
#define SCHED_ACTION_TRANSITION 4

/* What an OBS output stop means to the scheduler. */
typedef enum {
	SCHED_OUTPUT_STOP_IGNORE = 0,
	SCHED_OUTPUT_STOP_SYNC,
	SCHED_OUTPUT_STOP_USER,
	SCHED_OUTPUT_STOP_FAILURE,
	/* A failure while a restart is pending; the restart handles the next start. */
	SCHED_OUTPUT_STOP_FAILURE_IN_RESTART,
} sched_output_stop_t;

/* What the plugin must do with OBS after an action-runner tick. */
typedef enum {
	SCHED_RUNNER_NONE = 0,
	/* Start streaming for a scheduled START or an output retry. */
	SCHED_RUNNER_START,
	/*
	 * Start streaming because the restart delay ended. After a transition,
	 * only when the poll signaled START for the new broadcast.
	 */
	SCHED_RUNNER_START_AFTER_RESTART,
	/* Stop streaming for a scheduled STOP. */
	SCHED_RUNNER_STOP,
	/* Stop streaming for a RESTART or TRANSITION; the delay follows. */
	SCHED_RUNNER_STOP_FOR_RESTART,
	/* A RESTART or TRANSITION with the stream already stopped. */
	SCHED_RUNNER_RESTART_WAIT,
} sched_runner_cmd_t;

/*
 * Start lead must not exceed 2 minutes or the stream won't be
 * associated with the scheduled broadcast event at start time.
 */
#define SCHED_DEFAULT_START_LEAD_MINUTES 2
#define SCHED_DEFAULT_STOP_LAG_MINUTES   2

#define SCHED_BACKOFF_INITIAL_SEC 2
#define SCHED_BACKOFF_MAX_SEC     60

#define SCHED_POLL_MIN_SEC  30
#define SCHED_POLL_IDLE_SEC 300

/*
 * Delay between stop and start during a broadcast transition.
 * Must exceed 20s so the old session is fully ended before the
 * new connection is made.
 */
#define SCHED_RESTART_DELAY_SEC 30

/*
 * During an API outage, a transition may start the new broadcast from
 * cached data no older than this.
 */
#define SCHED_TRANSITION_FAILOPEN_MAX_AGE_SEC 180

/*
 * Auto-start fires this many seconds after the start-lead trigger so the
 * publish does not land on the :00 minute boundary.
 */
#define SCHED_START_OFFSET_SEC 10

/* Restart a stream that has not reached live within this window. */
#define SCHED_WATCHDOG_SEC 90

/* Maximum watchdog restarts per broadcast before giving up. */
#define SCHED_WATCHDOG_MAX_RESTARTS 3

/*
 * Delay before re-starting after the OBS output fails. The delay doubles
 * after each failure up to the max, so an outage does not stack an OBS
 * connect-failure dialog every few seconds.
 */
#define SCHED_OUTPUT_RETRY_SEC     20
#define SCHED_OUTPUT_RETRY_MAX_SEC 120

typedef struct {
	subsplash_client_t api;
	pthread_t thread;
	pthread_mutex_t lock;
	/*
	 * Shared with the UI and OBS output threads, so read and write these
	 * through the sched_atomic_* helpers.
	 */
	volatile long running;
	volatile long action;
	volatile long start_lead_minutes;
	volatile long stop_lag_minutes;

	/* Tracked broadcast state. */
	char acted_broadcast_id[SUBSPLASH_MAX_ID];
	bool acted_started;
	bool acted_stopped;

	/*
	 * Watchdog: restart a stream that never reaches live. Owned by the
	 * poll thread.
	 */
	time_t watchdog_deadline;
	int watchdog_restarts;
	bool watchdog_gave_up;

	/*
	 * Set when a broadcast transition signals TRANSITION, and cleared when
	 * the START for the new broadcast is signaled. That stream starts
	 * after the restart delay, so its watchdog window includes the delay.
	 * A user stop while it is set counts as a user stop of the new
	 * broadcast.
	 */
	bool transition_restart;

	/* Output retry: re-start after the OBS output fails. Poll-thread owned. */
	bool output_retry_pending;
	time_t output_retry_at;
	int output_retry_count;

	/*
	 * Set when this poll held a START behind a queued STOP, RESTART, or
	 * TRANSITION, so the next poll comes soon. Poll-thread owned.
	 */
	bool start_held;

	/* Manual stop guard and live state, owned by the poll thread. */
	bool user_stopped;
	bool broadcast_live;

	/*
	 * OBS output-stop events. The output-stop callback sets one and wakes
	 * the poll thread, which drains it on the next poll.
	 */
	volatile long user_stop_event;
	volatile long output_failure_event;

	/*
	 * Set when the user stops the stream. A queued START, RESTART, or
	 * TRANSITION is dropped while it is set, so a stop cannot be undone by an action
	 * queued just before it. Cleared when a new broadcast is tracked, or
	 * when the stop is not for a stream Sync started or is restarting.
	 */
	volatile long user_stop_latched;

	/*
	 * Cached start/end times from the tracked broadcast. Start is
	 * used to derive the adaptive poll interval; end is the primary
	 * STOP signal and safety net when the API is unreachable.
	 */
	time_t cached_start_epoch;
	time_t cached_end_epoch;

	/*
	 * The action runner's last stop time, so the poll arms the watchdog
	 * from the earliest start the runner allows. Turning Sync off keeps
	 * it. Guarded by lock.
	 */
	time_t last_stop_epoch;

	/*
	 * Time and status of the last fetch that returned a broadcast. Used
	 * to start a transition when the API is unavailable. Poll-thread owned.
	 */
	time_t last_fetch_ok_epoch;
	bool cached_scheduled;
	bool cached_live;
	bool cached_simulated_live;

	/* Retry backoff state for transient API failures. */
	int consecutive_failures;

	/*
	 * Set once the initial poll completes so the UI can distinguish a
	 * not-yet-confirmed "connecting" state from a genuinely connected one
	 * (consecutive_failures == 0 is true both before the first poll and
	 * after a successful one). Reset on each start. Accessed atomically as
	 * it's written by the poll thread and read by the UI thread.
	 */
	volatile long first_poll_done;

	/*
	 * Absolute (CLOCK_REALTIME) time of the next scheduled automatic
	 * poll, so the dock can show a "Next refresh" countdown. Set by the
	 * poll loop before each wait; 0 when not yet computed or stopped.
	 */
	time_t next_poll_epoch;

	/* UI-visible status strings. */
	char status_text[256];
	char next_broadcast_info[256];
	char last_activity[256];

	pthread_cond_t stop_cond;
	pthread_mutex_t stop_mutex;
	volatile bool stop_requested;
} scheduler_t;

/*
 * Action runner: drains scheduler actions on the UI thread and holds the
 * restart and Sync-stop state between OBS calls.
 *
 * A RESTART stops the stream, waits for OBS_FRONTEND_EVENT_STREAMING_STOPPED
 * (full cleanup) plus SCHED_RESTART_DELAY_SEC, then starts again. A
 * TRANSITION waits the same way, then starts only on a queued START. Polling
 * obs_frontend_streaming_active() alone is not safe: OBS clears that flag
 * before the RTMP connect thread exits, and a start during that teardown
 * crashes inside obs-outputs.
 *
 * Every start also waits SCHED_RESTART_DELAY_SEC after the last stop, from
 * any cause, so turning Sync off and on cannot start OBS during a teardown.
 *
 * The OBS output thread reads restart_pending and reads and writes
 * sync_stop_requested, so both use the sched_atomic_* helpers. The other
 * fields belong to the UI thread.
 */
typedef struct {
	volatile long restart_pending;
	bool restart_stream_fully_stopped;
	time_t restart_stop_time;
	/* The pending restart is a TRANSITION, so it waits for a START. */
	bool restart_needs_start;

	/*
	 * Set when Sync stops the stream, so the output-stop callback does
	 * not mistake that stop for a user stop.
	 */
	volatile long sync_stop_requested;
	time_t sync_stop_time;

	/*
	 * Time of the last OBS_FRONTEND_EVENT_STREAMING_STOPPED, or of the last
	 * Sync stop request when that is later. Turning Sync off keeps it. The
	 * runner copies it to scheduler_t.last_stop_epoch.
	 */
	time_t last_stop_time;
} sched_runner_t;

bool scheduler_init(scheduler_t *scheduler);
void scheduler_configure(scheduler_t *scheduler, const char *base_url, const char *client_id, const char *client_secret,
			 const char *app_key, int start_lead_minutes, int stop_lag_minutes);
bool scheduler_start(scheduler_t *scheduler);
void scheduler_stop(scheduler_t *scheduler);
void scheduler_destroy(scheduler_t *scheduler);
long scheduler_consume_action(scheduler_t *scheduler);
void scheduler_wake(scheduler_t *scheduler);
void scheduler_note_user_stop(scheduler_t *scheduler);
void scheduler_note_output_failure(scheduler_t *scheduler);
bool scheduler_user_stop_latched(scheduler_t *scheduler);
sched_output_stop_t scheduler_classify_output_stop(bool sync_stop_requested, bool output_success);
void scheduler_get_status(scheduler_t *scheduler, char *status, size_t status_len, char *next_broadcast,
			  size_t next_broadcast_len, char *last_activity, size_t last_activity_len);
int compute_poll_interval(const scheduler_t *scheduler);
int compute_output_retry_delay(int retry_count);
time_t scheduler_get_next_poll_epoch(scheduler_t *scheduler);

void sched_runner_init(sched_runner_t *runner);
sched_runner_cmd_t sched_runner_tick(sched_runner_t *runner, scheduler_t *scheduler, time_t now, bool streaming_active);
bool sched_runner_on_streaming_stopped(sched_runner_t *runner, scheduler_t *scheduler, time_t now);
sched_output_stop_t sched_runner_on_output_stop(sched_runner_t *runner, scheduler_t *scheduler, bool output_success);

#ifdef __cplusplus
}
#endif
