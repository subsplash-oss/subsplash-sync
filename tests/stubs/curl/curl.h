/*
 * Minimal fake <curl/curl.h> for unit tests.
 *
 * Provides the types and function signatures that subsplash-api.c
 * references so the file can compile without linking libcurl.
 */
#pragma once

#include <stddef.h>
#include <stdbool.h>

typedef void CURL;

typedef long long curl_off_t;

typedef enum {
	CURLE_OK = 0,
	CURLE_FAILED_INIT = 2,
	CURLE_COULDNT_CONNECT = 7,
} CURLcode;

typedef enum {
	CURLOPT_URL = 10002,
	CURLOPT_HTTPGET = 80,
	CURLOPT_HTTPHEADER = 10023,
	CURLOPT_WRITEFUNCTION = 20011,
	CURLOPT_WRITEDATA = 10001,
	CURLOPT_TIMEOUT = 13,
	CURLOPT_POST = 47,
	CURLOPT_POSTFIELDS = 10015,
	CURLOPT_NOPROGRESS = 43,
	CURLOPT_CONNECTTIMEOUT = 78,
	CURLOPT_NOSIGNAL = 99,
	CURLOPT_XFERINFODATA = 10057,
	CURLOPT_XFERINFOFUNCTION = 20219,
	CURLOPT_USERAGENT = 10018,
} CURLoption;

typedef enum {
	CURLINFO_RESPONSE_CODE = 0x200002,
} CURLINFO;

struct curl_slist {
	char *data;
	struct curl_slist *next;
};

CURL *curl_easy_init(void);
void curl_easy_cleanup(CURL *curl);
CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...);
CURLcode curl_easy_perform(CURL *curl);
CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...);
char *curl_easy_escape(CURL *curl, const char *string, int length);
const char *curl_easy_strerror(CURLcode code);
void curl_free(void *p);
struct curl_slist *curl_slist_append(struct curl_slist *list, const char *string);
void curl_slist_free_all(struct curl_slist *list);

/* ------------------------------------------------------------------ */
/* Test helpers: enqueue canned HTTP responses for curl_easy_perform.  */
/* ------------------------------------------------------------------ */

#define STUB_MAX_RESPONSES 8

void stub_reset(void);
void stub_enqueue_response(long http_code, const char *body);
void stub_set_default_response(long http_code, const char *body);
const char *stub_last_url(void);
const char *stub_last_user_agent(void);
bool stub_header_contains(const char *header);
