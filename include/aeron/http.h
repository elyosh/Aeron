#ifndef AERON_HTTP_H
#define AERON_HTTP_H

/*
 * Downloads a file over HTTPS, with libcurl. Build it with
 * AERON_ENABLE_HTTP.
 *
 * - Only HTTPS is allowed, and the server's certificate is checked.
 *   Redirects are followed only to HTTPS.
 * - The request carries nothing about the user: only the address and a
 *   fixed User-Agent.
 * - Connecting takes at most 10 s. A transfer that stays under 1 KiB/s for
 *   30 s fails.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum AeronHttpResult {
	AERON_HTTP_OK,
	AERON_HTTP_NOT_FOUND, /* the server answered 404 */
	/* The server can't be reached: its name doesn't resolve, the connection
	   or the TLS handshake fails, or it times out. Another request to the
	   same server would probably fail the same way. */
	AERON_HTTP_NO_CONNECTION,
	/* The server answered with another status, the transfer was cut, or the
	   file is larger than `max_size`. */
	AERON_HTTP_FAILED,
	AERON_HTTP_CANCELLED, /* `progress` returned false */
} AeronHttpResult;

/* Called during the transfer with the bytes received so far, and the file's
 * size or 0 when the server doesn't give it. Returns false to cancel. */
typedef bool (*AeronHttpProgress)(void* user, uint64_t received, uint64_t total);

/* Downloads `url` into memory, and blocks until it is done. `progress` may
 * be NULL. On AERON_HTTP_OK, *out holds the *out_size bytes of the file, and
 * the caller frees it. On AERON_HTTP_NO_CONNECTION and AERON_HTTP_FAILED,
 * `error` has the reason. Can be called from several threads at once. */
AeronHttpResult Aeron_HttpGet(const char* url, size_t max_size, AeronHttpProgress progress, void* user,
							  uint8_t** out, size_t* out_size, char* error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif /* AERON_HTTP_H */
