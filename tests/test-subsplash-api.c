/*
 * Unit tests for subsplash-api.c
 *
 * Static functions are accessed by #include-ing the source file.
 * OBS and curl dependencies are replaced with stubs (obs-stubs.c,
 * curl-stubs.c) linked at compile time.
 */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Include the source file directly to expose static functions.
 * Headers are intercepted by tests/stubs/ in the include path.
 */
#include "subsplash-api.c"

/* ================================================================== */
/* parse_iso8601 tests                                                */
/* ================================================================== */

static void test_parse_iso8601_standard(void **state)
{
	(void)state;
	time_t t = parse_iso8601("2026-06-08T15:30:00Z");
	assert_true(t != (time_t)-1);

	struct tm utc;
	gmtime_r(&t, &utc);
	assert_int_equal(utc.tm_year + 1900, 2026);
	assert_int_equal(utc.tm_mon + 1, 6);
	assert_int_equal(utc.tm_mday, 8);
	assert_int_equal(utc.tm_hour, 15);
	assert_int_equal(utc.tm_min, 30);
	assert_int_equal(utc.tm_sec, 0);
}

static void test_parse_iso8601_midnight(void **state)
{
	(void)state;
	time_t t = parse_iso8601("2026-01-01T00:00:00Z");
	assert_true(t != (time_t)-1);

	struct tm utc;
	gmtime_r(&t, &utc);
	assert_int_equal(utc.tm_year + 1900, 2026);
	assert_int_equal(utc.tm_mon + 1, 1);
	assert_int_equal(utc.tm_mday, 1);
	assert_int_equal(utc.tm_hour, 0);
	assert_int_equal(utc.tm_min, 0);
	assert_int_equal(utc.tm_sec, 0);
}

static void test_parse_iso8601_epoch(void **state)
{
	(void)state;
	time_t t = parse_iso8601("1970-01-01T00:00:00Z");
	assert_int_equal(t, 0);
}

static void test_parse_iso8601_malformed(void **state)
{
	(void)state;
	assert_int_equal(parse_iso8601("not-a-date"), (time_t)-1);
	assert_int_equal(parse_iso8601("2026-06-08"), (time_t)-1);
	assert_int_equal(parse_iso8601("2026-06-08T15:30"), (time_t)-1);
}

static void test_parse_iso8601_empty(void **state)
{
	(void)state;
	assert_int_equal(parse_iso8601(""), (time_t)-1);
}

/* ================================================================== */
/* curl_write_cb tests                                                */
/* ================================================================== */

static void test_curl_write_cb_basic(void **state)
{
	(void)state;
	struct curl_buf buf = {NULL, 0};

	const char *data = "hello";
	size_t written = curl_write_cb((void *)data, 1, 5, &buf);
	assert_int_equal(written, 5);
	assert_non_null(buf.data);
	assert_string_equal(buf.data, "hello");
	assert_int_equal(buf.size, 5);

	free(buf.data);
}

static void test_curl_write_cb_multiple(void **state)
{
	(void)state;
	struct curl_buf buf = {NULL, 0};

	curl_write_cb((void *)"abc", 1, 3, &buf);
	curl_write_cb((void *)"def", 1, 3, &buf);
	assert_int_equal(buf.size, 6);
	assert_string_equal(buf.data, "abcdef");

	free(buf.data);
}

static void test_curl_write_cb_empty(void **state)
{
	(void)state;
	struct curl_buf buf = {NULL, 0};

	size_t written = curl_write_cb((void *)"", 1, 0, &buf);
	assert_int_equal(written, 0);

	free(buf.data);
}

/* ================================================================== */
/* parse_broadcast_json tests                                         */
/* ================================================================== */

static void test_parse_broadcast_json_full(void **state)
{
	(void)state;
	const char *json = "{"
			   "  \"id\": \"abc-123\","
			   "  \"start_at\": \"2026-06-08T10:00:00Z\","
			   "  \"end_at\": \"2026-06-08T11:00:00Z\","
			   "  \"status\": \"scheduled\","
			   "  \"simulated_live\": false"
			   "}";

	obs_data_t *obj = obs_data_create_from_json(json);
	assert_non_null(obj);

	subsplash_broadcast_t b;
	memset(&b, 0, sizeof(b));
	parse_broadcast_json(obj, &b);

	assert_string_equal(b.id, "abc-123");
	assert_string_equal(b.start_at, "2026-06-08T10:00:00Z");
	assert_string_equal(b.end_at, "2026-06-08T11:00:00Z");
	assert_string_equal(b.status, "scheduled");
	assert_false(b.simulated_live);
	assert_true(b.valid);
	assert_true(b.start_epoch != (time_t)-1);
	assert_true(b.end_epoch != (time_t)-1);
	assert_true(b.end_epoch > b.start_epoch);

	obs_data_release(obj);
}

static void test_parse_broadcast_json_simulated(void **state)
{
	(void)state;
	const char *json = "{"
			   "  \"id\": \"sim-1\","
			   "  \"start_at\": \"2026-06-08T10:00:00Z\","
			   "  \"end_at\": \"2026-06-08T11:00:00Z\","
			   "  \"status\": \"live\","
			   "  \"simulated_live\": true"
			   "}";

	obs_data_t *obj = obs_data_create_from_json(json);
	assert_non_null(obj);

	subsplash_broadcast_t b;
	memset(&b, 0, sizeof(b));
	parse_broadcast_json(obj, &b);

	assert_true(b.simulated_live);
	assert_string_equal(b.status, "live");

	obs_data_release(obj);
}

static void test_parse_broadcast_json_missing_fields(void **state)
{
	(void)state;
	const char *json = "{ \"id\": \"partial\" }";

	obs_data_t *obj = obs_data_create_from_json(json);
	assert_non_null(obj);

	subsplash_broadcast_t b;
	memset(&b, 0, sizeof(b));
	parse_broadcast_json(obj, &b);

	assert_string_equal(b.id, "partial");
	assert_true(b.valid);
	/* Missing timestamps produce -1 from parse_iso8601. */
	assert_int_equal(b.start_epoch, (time_t)-1);
	assert_int_equal(b.end_epoch, (time_t)-1);

	obs_data_release(obj);
}

/* ================================================================== */
/* HTTP status code / auth error tests                                */
/*                                                                    */
/* Each test enqueues canned curl responses: first an auth token      */
/* (always 200), then the broadcasts response with the HTTP code      */
/* under test.                                                        */
/* ================================================================== */

static const char *fake_token_json = "{\"access_token\":\"tok\",\"expires_in\":3600}";

static void init_client(subsplash_client_t *c)
{
	subsplash_client_init(c, "https://test.example.com", "cid", "csecret", "MYAPP", false);
	c->token_expiry = 0;
}

static void test_fetch_broadcasts_returns_auth_error_on_401(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(401, "{\"code\":\"authorization\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_AUTH_ERROR);

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_clears_token_on_401(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(401, "{\"code\":\"unauthorized\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_AUTH_ERROR);
	assert_int_equal(client.access_token[0], '\0');
	assert_int_equal(client.token_expiry, 0);

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_keeps_token_on_403(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(403, "{\"code\":\"authorization\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_AUTH_ERROR);
	assert_true(client.access_token[0] != '\0');

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_returns_auth_error_on_403(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(403, "{\"code\":\"authorization\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_AUTH_ERROR);

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_returns_api_error_on_500(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(500, "{\"code\":\"internal\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_API_ERROR);

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_returns_ok_on_200(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(200, "{\"_embedded\":{\"broadcasts\":["
				   "{\"id\":\"b1\",\"start_at\":\"2026-06-08T10:00:00Z\","
				   "\"end_at\":\"2026-06-08T11:00:00Z\",\"status\":\"scheduled\","
				   "\"simulated_live\":false}"
				   "]}}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_OK);
	assert_true(b.valid);
	assert_string_equal(b.id, "b1");

	subsplash_client_destroy(&client);
}

/*
 * Regression (MED-12703): a just-ended broadcast can still be returned in
 * the upcoming window as the first result. The terminal-skip loop must look
 * past it and pick the next scheduled broadcast, rather than reporting no
 * data. This regressed when page[size] was reduced to 1, which left the
 * skip loop no room to reach the second result.
 */
static void test_fetch_broadcasts_skips_terminal_first_result(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(200, "{\"_embedded\":{\"broadcasts\":["
				   "{\"id\":\"ended-1\",\"start_at\":\"2026-06-08T09:00:00Z\","
				   "\"end_at\":\"2026-06-08T10:00:00Z\",\"status\":\"ended\","
				   "\"simulated_live\":false},"
				   "{\"id\":\"next-1\",\"start_at\":\"2026-06-08T11:00:00Z\","
				   "\"end_at\":\"2026-06-08T12:00:00Z\",\"status\":\"scheduled\","
				   "\"simulated_live\":false}"
				   "]}}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_OK);
	assert_true(b.valid);
	assert_string_equal(b.id, "next-1");
	assert_string_equal(b.status, "scheduled");

	subsplash_client_destroy(&client);
}

static void test_fetch_broadcasts_all_terminal_returns_no_data(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(200, "{\"_embedded\":{\"broadcasts\":["
				   "{\"id\":\"ended-1\",\"start_at\":\"2026-06-08T09:00:00Z\","
				   "\"end_at\":\"2026-06-08T10:00:00Z\",\"status\":\"ended\","
				   "\"simulated_live\":false},"
				   "{\"id\":\"vod-1\",\"start_at\":\"2026-06-08T08:00:00Z\","
				   "\"end_at\":\"2026-06-08T08:30:00Z\",\"status\":\"on-demand\","
				   "\"simulated_live\":false}"
				   "]}}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_broadcasts(&client, &b);
	assert_int_equal(result, SUBSPLASH_FETCH_NO_DATA);

	subsplash_client_destroy(&client);
}

static void test_fetch_by_id_returns_auth_error_on_403(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(403, "{\"code\":\"authorization\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_by_id(&client, "some-id", &b);
	assert_int_equal(result, SUBSPLASH_FETCH_AUTH_ERROR);

	subsplash_client_destroy(&client);
}

static void test_fetch_by_id_returns_not_found_on_404(void **state)
{
	(void)state;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(404, "{\"code\":\"not_found\"}");

	subsplash_client_t client;
	init_client(&client);

	subsplash_broadcast_t b;
	int result = subsplash_client_fetch_by_id(&client, "deleted-id", &b);
	assert_int_equal(result, SUBSPLASH_FETCH_NOT_FOUND);

	subsplash_client_destroy(&client);
}

static void test_test_connection_surfaces_auth_error(void **state)
{
	(void)state;
	stub_reset();
	/* First pair: authenticate + fetch_broadcasts (inside test_connection) */
	stub_enqueue_response(200, fake_token_json);
	stub_enqueue_response(403, "{\"code\":\"authorization\"}");

	subsplash_client_t client;
	init_client(&client);

	char status[256] = {0};
	bool ok = subsplash_client_test_connection(&client, status, sizeof(status));
	assert_false(ok);
	assert_non_null(strstr(status, "not authorized"));

	subsplash_client_destroy(&client);
}

/* ================================================================== */
/* build_token_post_fields tests                                      */
/* ================================================================== */

static void test_build_token_post_fields_plain(void **state)
{
	(void)state;
	char buf[512];
	bool ok = build_token_post_fields(NULL, buf, sizeof(buf), "abc123", "secretXYZ");
	assert_true(ok);
	assert_string_equal(buf, "client_id=abc123&client_secret=secretXYZ&grant_type=client_credentials");
}

static void test_build_token_post_fields_encodes_special_chars(void **state)
{
	(void)state;
	char buf[512];
	/* A secret containing & = + % / must be percent-encoded so it
	 * doesn't corrupt the form body and silently break auth. */
	bool ok = build_token_post_fields(NULL, buf, sizeof(buf), "client&id", "se=cr+et%/");
	assert_true(ok);
	assert_string_equal(buf,
			    "client_id=client%26id&client_secret=se%3Dcr%2Bet%25%2F&grant_type=client_credentials");
}

static void test_build_token_post_fields_truncation(void **state)
{
	(void)state;
	char tiny[8];
	bool ok = build_token_post_fields(NULL, tiny, sizeof(tiny), "abc123", "secretXYZ");
	assert_false(ok);
}

static void test_requests_name_sync_and_mark_enabled_only_when_set(void **state)
{
	(void)state;
	subsplash_client_t client;
	init_client(&client);

	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	assert_true(subsplash_client_authenticate(&client));
	assert_string_equal(stub_last_user_agent(), "subsplash-sync/0.0.0");
	assert_false(stub_header_contains("X-Subsplash-Sync-Enabled: true"));

	subsplash_client_set_sync_enabled(&client, true);
	client.access_token[0] = '\0';
	client.token_expiry = 0;
	stub_reset();
	stub_enqueue_response(200, fake_token_json);
	assert_true(subsplash_client_authenticate(&client));
	assert_string_equal(stub_last_user_agent(), "subsplash-sync/0.0.0; sync-enabled");
	assert_true(stub_header_contains("X-Subsplash-Sync-Enabled: true"));

	subsplash_client_destroy(&client);
}

static void test_broadcast_get_marks_enabled_only_when_set(void **state)
{
	(void)state;
	const char *broadcasts = "{\"_embedded\":{\"broadcasts\":["
				 "{\"id\":\"next-1\",\"start_at\":\"2026-06-08T11:00:00Z\","
				 "\"end_at\":\"2026-06-08T12:00:00Z\",\"status\":\"scheduled\","
				 "\"simulated_live\":false}]}}";
	subsplash_client_t client;
	subsplash_broadcast_t b;

	init_client(&client);
	snprintf(client.access_token, sizeof(client.access_token), "tok");
	client.token_expiry = time(NULL) + 3600;

	stub_reset();
	stub_enqueue_response(200, broadcasts);
	assert_int_equal(subsplash_client_fetch_broadcasts(&client, &b), SUBSPLASH_FETCH_OK);
	assert_string_equal(stub_last_user_agent(), "subsplash-sync/0.0.0");
	assert_false(stub_header_contains("X-Subsplash-Sync-Enabled: true"));

	subsplash_client_set_sync_enabled(&client, true);
	stub_reset();
	stub_enqueue_response(200, broadcasts);
	assert_int_equal(subsplash_client_fetch_broadcasts(&client, &b), SUBSPLASH_FETCH_OK);
	assert_string_equal(stub_last_user_agent(), "subsplash-sync/0.0.0; sync-enabled");
	assert_true(stub_header_contains("X-Subsplash-Sync-Enabled: true"));

	subsplash_client_destroy(&client);
}

/* ================================================================== */
/* main                                                               */
/* ================================================================== */

int main(void)
{
	const struct CMUnitTest tests[] = {
		/* ISO-8601 parsing */
		cmocka_unit_test(test_parse_iso8601_standard),
		cmocka_unit_test(test_parse_iso8601_midnight),
		cmocka_unit_test(test_parse_iso8601_epoch),
		cmocka_unit_test(test_parse_iso8601_malformed),
		cmocka_unit_test(test_parse_iso8601_empty),
		/* curl write callback */
		cmocka_unit_test(test_curl_write_cb_basic),
		cmocka_unit_test(test_curl_write_cb_multiple),
		cmocka_unit_test(test_curl_write_cb_empty),
		/* broadcast JSON parsing */
		cmocka_unit_test(test_parse_broadcast_json_full),
		cmocka_unit_test(test_parse_broadcast_json_simulated),
		cmocka_unit_test(test_parse_broadcast_json_missing_fields),
		/* HTTP status / auth errors */
		cmocka_unit_test(test_fetch_broadcasts_returns_auth_error_on_401),
		cmocka_unit_test(test_fetch_broadcasts_clears_token_on_401),
		cmocka_unit_test(test_fetch_broadcasts_keeps_token_on_403),
		cmocka_unit_test(test_fetch_broadcasts_returns_auth_error_on_403),
		cmocka_unit_test(test_fetch_broadcasts_returns_api_error_on_500),
		cmocka_unit_test(test_fetch_broadcasts_returns_ok_on_200),
		cmocka_unit_test(test_fetch_broadcasts_skips_terminal_first_result),
		cmocka_unit_test(test_fetch_broadcasts_all_terminal_returns_no_data),
		cmocka_unit_test(test_fetch_by_id_returns_auth_error_on_403),
		cmocka_unit_test(test_fetch_by_id_returns_not_found_on_404),
		cmocka_unit_test(test_test_connection_surfaces_auth_error),
		cmocka_unit_test(test_requests_name_sync_and_mark_enabled_only_when_set),
		cmocka_unit_test(test_broadcast_get_marks_enabled_only_when_set),
		/* auth POST body construction */
		cmocka_unit_test(test_build_token_post_fields_plain),
		cmocka_unit_test(test_build_token_post_fields_encodes_special_chars),
		cmocka_unit_test(test_build_token_post_fields_truncation),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
