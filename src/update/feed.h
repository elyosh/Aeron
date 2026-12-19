#ifndef AERON_UPDATE_FEED_H
#define AERON_UPDATE_FEED_H

/*
 * Reads an update feed. include/aeron/update.h describes the file.
 */

#include "aeron/update.h"

/* Reads the `size` bytes of a feed file.
 *
 * - `channel` is the channel that was asked for. One of its keys must have
 *   signed the feed's text, and the feed's "channel" must be its name.
 * - `platform` is the key of the entry to read in "packages".
 *   AeronUpdate_Platform returns it for this build.
 *
 * The signature is checked before anything else is read from the text. On
 * AERON_UPDATE_OK, *out describes the feed's build. On any other result,
 * *out is all zeros and `error` has the reason, for the log. `error` may be
 * NULL.
 *
 * A value of the wrong type, or one that isn't allowed, makes the feed
 * invalid. The notes are the exception, because the game only shows them: a
 * line that is too long is cut, a character that isn't printable ASCII
 * becomes '?', and lines after the first AERON_UPDATE_MAX_NOTES are
 * dropped. */
AeronUpdateResult AeronUpdateFeed_Read(const uint8_t* data, size_t size, const AeronUpdateChannel* channel,
									   const char* platform, AeronUpdateInfo* out, char* error,
									   size_t error_size);

/* Returns true when `info` is an update for the build with the number
 * `build`: it has a package for this platform, and its number is higher. */
bool AeronUpdateFeed_IsNewer(const AeronUpdateInfo* info, int64_t build);

#endif /* AERON_UPDATE_FEED_H */
