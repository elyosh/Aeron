#include "aeron/http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* CURLOPT_PROTOCOLS and CURLOPT_REDIR_PROTOCOLS are deprecated since curl
 * 7.85. They are used because a Linux package runs with the computer's
 * libcurl, which can be older than that and doesn't know the options that
 * replace them. */
#define CURL_DISABLE_DEPRECATION

#include <SDL3/SDL_mutex.h>
#include <curl/curl.h>

#define CONNECT_TIMEOUT_MS 10000L
#define LOW_SPEED_BYTES_PER_SECOND 1024L
#define LOW_SPEED_SECONDS 30L
#define MAX_REDIRECTS 5L
#define USER_AGENT "aeron-http"

typedef struct Transfer {
	uint8_t* bytes;
	size_t size;
	size_t capacity;
	size_t max_size;
	bool too_large;
	bool out_of_memory;
	AeronHttpProgress progress;
	void* user;
} Transfer;

static size_t receive(char* data, size_t size, size_t count, void* user) {
	Transfer* t = user;
	const size_t added = size * count;
	if (added > t->max_size - t->size) {
		t->too_large = true;
		return 0;
	}
	if (t->size + added > t->capacity) {
		size_t capacity = t->capacity ? t->capacity * 2 : 65536;
		while (capacity < t->size + added)
			capacity *= 2;
		if (capacity > t->max_size)
			capacity = t->max_size;
		uint8_t* bytes = realloc(t->bytes, capacity);
		if (!bytes) {
			t->out_of_memory = true;
			return 0;
		}
		t->bytes = bytes;
		t->capacity = capacity;
	}
	memcpy(t->bytes + t->size, data, added);
	t->size += added;
	return added;
}

static int transfer_progress(void* user, curl_off_t total, curl_off_t received, curl_off_t upload_total,
							 curl_off_t uploaded) {
	(void)upload_total;
	(void)uploaded;
	const Transfer* t = user;
	return t->progress && !t->progress(t->user, (uint64_t)received, total > 0 ? (uint64_t)total : 0) ? 1 : 0;
}

/* Starts libcurl once. Before version 7.84, libcurl's own start isn't safe
 * to call from two threads at once. It is never stopped: the program uses it
 * until it ends. */
static bool start_curl(void) {
	static SDL_InitState state;
	static bool started;
	if (SDL_ShouldInit(&state)) {
		started = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
		SDL_SetInitialized(&state, true);
	}
	return started;
}

static bool no_connection(CURLcode code) {
	switch (code) {
		case CURLE_COULDNT_RESOLVE_PROXY:
		case CURLE_COULDNT_RESOLVE_HOST:
		case CURLE_COULDNT_CONNECT:
		case CURLE_OPERATION_TIMEDOUT:
		case CURLE_SSL_CONNECT_ERROR:
		case CURLE_PEER_FAILED_VERIFICATION:
			return true;
		default:
			return false;
	}
}

AeronHttpResult Aeron_HttpGet(const char* url, size_t max_size, AeronHttpProgress progress, void* user,
							  uint8_t** out, size_t* out_size, char* error, size_t error_size) {
	*out = NULL;
	*out_size = 0;
	if (error_size)
		error[0] = '\0';
	CURL* curl = start_curl() ? curl_easy_init() : NULL;
	if (!curl) {
		snprintf(error, error_size, "libcurl can't start");
		return AERON_HTTP_FAILED;
	}
	Transfer transfer = { .max_size = max_size, .progress = progress, .user = user };
	char reason[CURL_ERROR_SIZE] = "";
	bool set = true;
#define SET(option, value) set = set && curl_easy_setopt(curl, option, value) == CURLE_OK
	SET(CURLOPT_URL, url);
	SET(CURLOPT_NOSIGNAL, 1L);
	SET(CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
	SET(CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
	SET(CURLOPT_FOLLOWLOCATION, 1L);
	SET(CURLOPT_MAXREDIRS, MAX_REDIRECTS);
	SET(CURLOPT_SSL_VERIFYPEER, 1L);
	SET(CURLOPT_SSL_VERIFYHOST, 2L);
	SET(CURLOPT_CONNECTTIMEOUT_MS, CONNECT_TIMEOUT_MS);
	SET(CURLOPT_LOW_SPEED_LIMIT, LOW_SPEED_BYTES_PER_SECOND);
	SET(CURLOPT_LOW_SPEED_TIME, LOW_SPEED_SECONDS);
	SET(CURLOPT_USERAGENT, USER_AGENT);
	/* A status of 400 or more is an error, and its page isn't downloaded. */
	SET(CURLOPT_FAILONERROR, 1L);
	SET(CURLOPT_ERRORBUFFER, reason);
	SET(CURLOPT_WRITEFUNCTION, receive);
	SET(CURLOPT_WRITEDATA, &transfer);
	SET(CURLOPT_XFERINFOFUNCTION, transfer_progress);
	SET(CURLOPT_XFERINFODATA, &transfer);
	SET(CURLOPT_NOPROGRESS, 0L);
#undef SET
	const CURLcode code = set ? curl_easy_perform(curl) : CURLE_FAILED_INIT;
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	curl_easy_cleanup(curl);

	AeronHttpResult result = AERON_HTTP_FAILED;
	/* The status is read before libcurl's code: for a status of 400 or
	   more, the code depends on libcurl's version and on the HTTP version. */
	if (code == CURLE_ABORTED_BY_CALLBACK) {
		result = AERON_HTTP_CANCELLED;
	} else if (status == 404) {
		result = AERON_HTTP_NOT_FOUND;
	} else if (status >= 400) {
		snprintf(error, error_size, "the server answered with status %ld", status);
	} else if (code == CURLE_OK) {
		result = AERON_HTTP_OK;
	} else if (transfer.too_large) {
		snprintf(error, error_size, "the file is larger than %zu bytes", max_size);
	} else if (transfer.out_of_memory) {
		snprintf(error, error_size, "out of memory");
	} else {
		snprintf(error, error_size, "%s", reason[0] ? reason : curl_easy_strerror(code));
		if (no_connection(code))
			result = AERON_HTTP_NO_CONNECTION;
	}
	if (result == AERON_HTTP_OK) {
		*out = transfer.bytes;
		*out_size = transfer.size;
	} else {
		free(transfer.bytes);
	}
	return result;
}
