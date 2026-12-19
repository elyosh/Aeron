#include "feed.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "verify.h"

/* The signature line is 64 bytes in base64, then a line feed. */
#define SIGNATURE_TEXT_SIZE 88
#define SIGNATURE_LINE_SIZE (SIGNATURE_TEXT_SIZE + 1)

/* A JSON number is a double, which holds every integer up to 2^53
 * exactly. */
#define MAX_INTEGER 9007199254740992LL

#define SHA512_TEXT_SIZE (AERON_UPDATE_SHA512_SIZE * 2)

#if defined(_WIN32)
#define PLATFORM_OS "windows"
#elif defined(__APPLE__)
#define PLATFORM_OS "macos"
#elif defined(__linux__)
#define PLATFORM_OS "linux"
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define PLATFORM_ARCH "x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define PLATFORM_ARCH "arm64"
#endif

const char* AeronUpdate_Platform(void) {
#if defined(PLATFORM_OS) && defined(PLATFORM_ARCH)
	return PLATFORM_OS "-" PLATFORM_ARCH;
#else
	return "";
#endif
}

/* Holds the buffer that gets the reason why a feed is refused. */
typedef struct Reader {
	char* error;
	size_t error_size;
} Reader;

/* Writes the reason and returns false, so that a check can end with
 * `return fail(...)`. */
static bool fail(const Reader* r, const char* format, ...) {
	if (r->error && r->error_size > 0) {
		va_list args;
		va_start(args, format);
		vsnprintf(r->error, r->error_size, format, args);
		va_end(args);
	}
	return false;
}

static int base64_value(uint8_t c) {
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '+')
		return 62;
	if (c == '/')
		return 63;
	return -1;
}

/* Decodes the SIGNATURE_TEXT_SIZE characters of a signature. 64 bytes are
 * 21 groups of 3 bytes and one last byte. In base64 that is 21 groups of 4
 * characters, then 2 characters and "==". The bits of the last group that
 * hold no data must be 0, so that a signature can be written in only one
 * way. */
static bool decode_signature(const uint8_t* text, uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE]) {
	int v[4];
	for (int group = 0; group < 21; group++) {
		for (int i = 0; i < 4; i++) {
			v[i] = base64_value(text[group * 4 + i]);
			if (v[i] < 0)
				return false;
		}
		signature[group * 3] = (uint8_t)(v[0] << 2 | v[1] >> 4);
		signature[group * 3 + 1] = (uint8_t)((v[1] & 0x0F) << 4 | v[2] >> 2);
		signature[group * 3 + 2] = (uint8_t)((v[2] & 0x03) << 6 | v[3]);
	}
	v[0] = base64_value(text[84]);
	v[1] = base64_value(text[85]);
	if (v[0] < 0 || v[1] < 0 || (v[1] & 0x0F) != 0 || text[86] != '=' || text[87] != '=')
		return false;
	signature[63] = (uint8_t)(v[0] << 2 | v[1] >> 4);
	return true;
}

static int hex_value(char c) {
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Decodes `size` bytes from the 2 * `size` hexadecimal characters of
 * `text`. Returns false when `text` has another length or a character that
 * isn't hexadecimal. */
static bool decode_hex(const char* text, uint8_t* out, size_t size) {
	if (strlen(text) != size * 2)
		return false;
	for (size_t i = 0; i < size; i++) {
		const int high = hex_value(text[i * 2]);
		const int low = hex_value(text[i * 2 + 1]);
		if (high < 0 || low < 0)
			return false;
		out[i] = (uint8_t)(high << 4 | low);
	}
	return true;
}

static bool is_printable_ascii(char c) { return c >= 0x20 && c <= 0x7E; }

/* Reads the string at `key` into `out`. The string must be shorter than
 * `out_size` and have only printable ASCII characters. A required string
 * can't be empty. A string that isn't required and is missing reads as
 * "". */
static bool read_string(const Reader* r, const cJSON* object, const char* key, bool required, char* out,
						size_t out_size) {
	const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
	out[0] = '\0';
	if (!item)
		return required ? fail(r, "the feed has no \"%s\"", key) : true;
	if (!cJSON_IsString(item))
		return fail(r, "\"%s\" isn't a string", key);
	const char* text = item->valuestring;
	const size_t length = strlen(text);
	if (length >= out_size)
		return fail(r, "\"%s\" is longer than %d characters", key, (int)out_size - 1);
	if (required && length == 0)
		return fail(r, "\"%s\" is empty", key);
	for (size_t i = 0; i < length; i++) {
		if (!is_printable_ascii(text[i]))
			return fail(r, "\"%s\" has a character that isn't printable ASCII", key);
	}
	memcpy(out, text, length + 1);
	return true;
}

/* Reads the address at `key` into `out`, which holds AERON_UPDATE_URL_SIZE
 * characters. The address must start with "https://". */
static bool read_url(const Reader* r, const cJSON* object, const char* key, bool required, char* out) {
	static const char scheme[] = "https://";
	const size_t scheme_length = sizeof scheme - 1;
	if (!read_string(r, object, key, required, out, AERON_UPDATE_URL_SIZE))
		return false;
	if (out[0] == '\0')
		return true;
	if (strncmp(out, scheme, scheme_length) != 0 || out[scheme_length] == '\0' || strchr(out, ' ')) {
		out[0] = '\0';
		return fail(r, "\"%s\" isn't an HTTPS address", key);
	}
	return true;
}

/* Reads the whole number at `key`, which must be from `min` to `max`. `max`
 * is at most MAX_INTEGER. A number that isn't required and is missing reads
 * as `fallback`. */
static bool read_integer(const Reader* r, const cJSON* object, const char* key, bool required, int64_t min,
						 int64_t max, int64_t fallback, int64_t* out) {
	const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
	*out = fallback;
	if (!item)
		return required ? fail(r, "the feed has no \"%s\"", key) : true;
	if (!cJSON_IsNumber(item))
		return fail(r, "\"%s\" isn't a number", key);
	const double value = item->valuedouble;
	/* The test is written this way so that a NaN fails it. */
	if (!(value >= (double)min && value <= (double)max))
		return fail(r, "\"%s\" must be from %lld to %lld", key, (long long)min, (long long)max);
	if ((double)(int64_t)value != value)
		return fail(r, "\"%s\" isn't a whole number", key);
	*out = (int64_t)value;
	return true;
}

static bool read_notes(const Reader* r, const cJSON* root, AeronUpdateInfo* info) {
	const cJSON* notes = cJSON_GetObjectItemCaseSensitive(root, "notes");
	const cJSON* note;
	if (!notes)
		return true;
	if (!cJSON_IsArray(notes))
		return fail(r, "\"notes\" isn't an array");
	cJSON_ArrayForEach(note, notes) {
		if (info->note_count == AERON_UPDATE_MAX_NOTES)
			break;
		if (!cJSON_IsString(note))
			return fail(r, "a line of \"notes\" isn't a string");
		const char* text = note->valuestring;
		if (text[0] == '\0')
			continue;
		char* line = info->notes[info->note_count++];
		size_t length = 0;
		while (length < AERON_UPDATE_NOTE_SIZE - 1 && text[length] != '\0') {
			line[length] = is_printable_ascii(text[length]) ? text[length] : '?';
			length++;
		}
		line[length] = '\0';
	}
	return true;
}

static bool read_package(const Reader* r, const cJSON* entry, AeronUpdatePackage* package) {
	char sha512[SHA512_TEXT_SIZE + 1];
	int64_t value;
	if (!cJSON_IsObject(entry))
		return fail(r, "this platform's package isn't an object");
	if (!read_url(r, entry, "url", true, package->url))
		return false;
	if (!read_integer(r, entry, "size", true, 1, MAX_INTEGER, 0, &value))
		return false;
	package->size = (uint64_t)value;
	if (!read_integer(r, entry, "unpacked_size", true, 1, MAX_INTEGER, 0, &value))
		return false;
	package->unpacked_size = (uint64_t)value;
	if (!read_string(r, entry, "sha512", true, sha512, sizeof sha512))
		return false;
	if (!decode_hex(sha512, package->sha512, sizeof package->sha512))
		return fail(r, "\"sha512\" isn't %d hexadecimal characters", SHA512_TEXT_SIZE);
	if (!read_string(r, entry, "min_os", false, package->min_os, sizeof package->min_os))
		return false;
	if (!read_integer(r, entry, "updater", true, 1, INT_MAX, 0, &value))
		return false;
	package->updater = (int)value;
	if (!read_integer(r, entry, "config_version", false, 0, INT_MAX, 0, &value))
		return false;
	package->config_version = (int)value;
	return true;
}

/* Reads the feed's JSON object into *info. `rest` is the text after the
 * object, up to `end`. */
static AeronUpdateResult read_root(const Reader* r, const cJSON* root, const char* rest, const char* end,
								   const AeronUpdateChannel* channel, const char* platform,
								   AeronUpdateInfo* info) {
	int64_t format;
	if (!cJSON_IsObject(root)) {
		fail(r, "the feed's text isn't a JSON object");
		return AERON_UPDATE_FEED_INVALID;
	}
	for (; rest < end; rest++) {
		if (*rest != ' ' && *rest != '\t' && *rest != '\n' && *rest != '\r') {
			fail(r, "the feed has text after its JSON object");
			return AERON_UPDATE_FEED_INVALID;
		}
	}

	if (!read_integer(r, root, "format", true, 1, MAX_INTEGER, 0, &format))
		return AERON_UPDATE_FEED_INVALID;
	if (format > AERON_UPDATE_FEED_FORMAT) {
		fail(r, "the feed's format is %lld, and this build reads format %d", (long long)format,
			 AERON_UPDATE_FEED_FORMAT);
		return AERON_UPDATE_FEED_TOO_NEW;
	}

	if (!read_string(r, root, "channel", true, info->channel, sizeof info->channel))
		return AERON_UPDATE_FEED_INVALID;
	if (strcmp(info->channel, channel->name) != 0) {
		fail(r, "the feed is for the %s channel, not the %s channel", info->channel, channel->name);
		return AERON_UPDATE_FEED_WRONG_CHANNEL;
	}

	if (!read_integer(r, root, "build", true, 1, MAX_INTEGER, 0, &info->build) ||
		!read_string(r, root, "version", true, info->version, sizeof info->version) ||
		!read_string(r, root, "commit", false, info->commit, sizeof info->commit) ||
		!read_string(r, root, "date", false, info->date, sizeof info->date) || !read_notes(r, root, info) ||
		!read_url(r, root, "notes_url", false, info->notes_url))
		return AERON_UPDATE_FEED_INVALID;

	const cJSON* packages = cJSON_GetObjectItemCaseSensitive(root, "packages");
	if (!packages) {
		fail(r, "the feed has no \"packages\"");
		return AERON_UPDATE_FEED_INVALID;
	}
	if (!cJSON_IsObject(packages)) {
		fail(r, "\"packages\" isn't an object");
		return AERON_UPDATE_FEED_INVALID;
	}
	const cJSON* entry =
		platform && platform[0] != '\0' ? cJSON_GetObjectItemCaseSensitive(packages, platform) : NULL;
	if (entry) {
		if (!read_package(r, entry, &info->package))
			return AERON_UPDATE_FEED_INVALID;
		info->has_package = true;
	}
	return AERON_UPDATE_OK;
}

AeronUpdateResult AeronUpdateFeed_Read(const uint8_t* data, size_t size, const AeronUpdateChannel* channel,
									   const char* platform, AeronUpdateInfo* out, char* error,
									   size_t error_size) {
	const Reader r = { error, error_size };
	uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE];

	memset(out, 0, sizeof *out);
	if (error && error_size > 0)
		error[0] = '\0';

	if (size > AERON_UPDATE_FEED_MAX_SIZE) {
		fail(&r, "the feed is larger than %d bytes", AERON_UPDATE_FEED_MAX_SIZE);
		return AERON_UPDATE_FEED_INVALID;
	}
	if (size <= SIGNATURE_LINE_SIZE || data[SIGNATURE_TEXT_SIZE] != '\n' ||
		!decode_signature(data, signature)) {
		fail(&r, "the feed doesn't start with a signature line");
		return AERON_UPDATE_FEED_INVALID;
	}

	/* The text is trusted only after this check. Nothing reads it before. */
	const uint8_t* text = data + SIGNATURE_LINE_SIZE;
	const size_t text_size = size - SIGNATURE_LINE_SIZE;
	bool is_signed = false;
	for (int i = 0; i < channel->key_count && !is_signed; i++)
		is_signed = AeronUpdateVerify_Signature(signature, channel->keys[i], text, text_size);
	if (!is_signed) {
		fail(&r, "no key of the %s channel signed the feed", channel->name);
		return AERON_UPDATE_FEED_BAD_SIGNATURE;
	}

	const char* rest = NULL;
	cJSON* root = cJSON_ParseWithLengthOpts((const char*)text, text_size, &rest, false);
	if (!root) {
		fail(&r, "the feed's text isn't JSON");
		return AERON_UPDATE_FEED_INVALID;
	}
	/* A refused feed must leave *out at zero, so the values are read into a
	   copy. */
	AeronUpdateInfo info;
	memset(&info, 0, sizeof info);
	const AeronUpdateResult result =
		read_root(&r, root, rest, (const char*)text + text_size, channel, platform, &info);
	cJSON_Delete(root);
	if (result == AERON_UPDATE_OK)
		*out = info;
	return result;
}

bool AeronUpdateFeed_IsNewer(const AeronUpdateInfo* info, int64_t build) {
	return info->has_package && info->build > build;
}
