#ifndef AERON_UPDATE_H
#define AERON_UPDATE_H

/*
 * Reads the signed feed that tells a game about its newest build, downloads
 * that build into a staging folder beside the game, and exchanges it with
 * the installed files. Build it with AERON_ENABLE_UPDATE.
 *
 * A feed is a small file that describes the newest build of a channel, such
 * as "stable" or "development". Its first line is an Ed25519 signature in
 * base64. The rest is the JSON text that was signed:
 *
 *   {
 *     "format": 1,
 *     "channel": "development",
 *     "build": 1532,
 *     "version": "70a22b3",
 *     "commit": "70a22b310abaeb96693a02865ae70cb074f1872d",
 *     "date": "2026-12-13T22:04:00Z",
 *     "notes": ["One line for each change"],
 *     "notes_url": "https://example.org/notes",
 *     "packages": {
 *       "linux-x86_64": {
 *         "url": "https://example.org/game-linux-x86_64-update.tar.zst",
 *         "size": 51234567,
 *         "unpacked_size": 143000000,
 *         "sha512": "128 hexadecimal characters",
 *         "min_os": "2.31",
 *         "updater": 1,
 *         "config_version": 2
 *       }
 *     }
 *   }
 *
 * - "commit", "date", "notes", "notes_url", "min_os" and "config_version"
 *   are optional. The other keys are required.
 * - The reader ignores keys that it doesn't know.
 * - "packages" has one entry for each platform. The entry's key is the name
 *   that AeronUpdate_Platform returns. A platform without an entry gets no
 *   update.
 * - A game trusts a feed only because of its signature. It doesn't trust
 *   the server that the feed comes from.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A key is an Ed25519 public key. */
#define AERON_UPDATE_KEY_SIZE 32
#define AERON_UPDATE_SHA512_SIZE 64

/* The reader only reads a feed with this "format". */
#define AERON_UPDATE_FEED_FORMAT 1
/* The reader refuses a feed file that is larger than this. */
#define AERON_UPDATE_FEED_MAX_SIZE (64 * 1024)

/* The string sizes include the terminator. */
#define AERON_UPDATE_NAME_SIZE 32
#define AERON_UPDATE_VERSION_SIZE 64
#define AERON_UPDATE_COMMIT_SIZE 41
#define AERON_UPDATE_URL_SIZE 512
#define AERON_UPDATE_MAX_NOTES 20
#define AERON_UPDATE_NOTE_SIZE 121

typedef enum AeronUpdateResult {
	AERON_UPDATE_OK,
	/* The file isn't a feed: it is too large, it has no signature line, its
	   text isn't JSON, or a key is missing or has a value that isn't
	   allowed. */
	AERON_UPDATE_FEED_INVALID,
	/* None of the channel's keys signed the feed's text. */
	AERON_UPDATE_FEED_BAD_SIGNATURE,
	/* The feed is signed, but it is another channel's feed. */
	AERON_UPDATE_FEED_WRONG_CHANNEL,
	/* The feed's "format" is higher than AERON_UPDATE_FEED_FORMAT. This
	   build can't read it, and the player has to download the new version
	   by hand. */
	AERON_UPDATE_FEED_TOO_NEW,
	/* The caller set `cancel` in the progress. */
	AERON_UPDATE_CANCELLED,
	/* The server can't be reached. */
	AERON_UPDATE_NO_CONNECTION,
	/* The download failed for another reason. */
	AERON_UPDATE_DOWNLOAD_FAILED,
	/* The server doesn't have the package. For a channel whose packages are
	   replaced at each build, a newer build was published since the feed was
	   read. */
	AERON_UPDATE_PACKAGE_GONE,
	/* The package doesn't have the size or the hash that the feed gives, it
	   can't be decompressed, or its archive has an entry that isn't
	   allowed. */
	AERON_UPDATE_PACKAGE_DAMAGED,
	/* The package is larger than the updater accepts, or the computer
	   doesn't have the memory to unpack it. */
	AERON_UPDATE_NO_MEMORY,
	/* The files can't be written: the drive is full, or the game may not
	   write to its folder. */
	AERON_UPDATE_WRITE_FAILED,
	/* Another copy of the game is downloading or installing a build. */
	AERON_UPDATE_BUSY,
	/* The game can't update itself (AeronUpdate_InstallStatus). */
	AERON_UPDATE_CANT_INSTALL,
} AeronUpdateResult;

/* The version of the install steps that this updater knows. It installs a
 * package only when the package's `updater` isn't higher. */
#define AERON_UPDATE_UPDATER_VERSION 1

/* Tells whether a game can install an update by itself. For every value
 * but AERON_UPDATE_INSTALL_OK, the player has to download the new version
 * by hand. */
typedef enum AeronUpdateInstallStatus {
	AERON_UPDATE_INSTALL_OK,
	/* The build has no updater. On Windows and Linux, its folder has no
	   package-files.txt. */
	AERON_UPDATE_INSTALL_NO_UPDATER,
	/* The game may not write to the folder that it is in. */
	AERON_UPDATE_INSTALL_CANT_WRITE,
	/* macOS runs the game from its disk image, or from a temporary copy
	   because the player didn't move it after the download. */
	AERON_UPDATE_INSTALL_NOT_MOVED,
	/* The new build needs a newer system than this computer has. */
	AERON_UPDATE_INSTALL_SYSTEM_TOO_OLD,
	/* The package needs a newer updater than this build has. */
	AERON_UPDATE_INSTALL_UPDATER_TOO_OLD,
} AeronUpdateInstallStatus;

typedef enum AeronUpdatePhase {
	AERON_UPDATE_PHASE_DOWNLOAD,
	AERON_UPDATE_PHASE_CHECK,
	AERON_UPDATE_PHASE_EXTRACT,
} AeronUpdatePhase;

/* Shows how far a download is, and stops it. The thread that downloads
 * writes `phase`, `done` and `total`. Another thread may read them and may
 * set `cancel`. Each one is a single int, so a read never sees half of a
 * write. */
typedef struct AeronUpdateProgress {
	/* `phase` is an AeronUpdatePhase. `done` and `total` are in KiB, and
	   start again from 0 in each phase. `total` is 0 in the check phase. */
	volatile int phase;
	volatile int done;
	volatile int total;
	/* Set it to a value that isn't 0 to stop the download. */
	volatile int cancel;
} AeronUpdateProgress;

/* Names a channel and lists the public keys that may sign its feed. */
typedef struct AeronUpdateChannel {
	const char* name;
	const uint8_t (*keys)[AERON_UPDATE_KEY_SIZE];
	int key_count;
} AeronUpdateChannel;

/* Describes the file to download for one platform. */
typedef struct AeronUpdatePackage {
	/* The reader only accepts an address that starts with "https://". */
	char url[AERON_UPDATE_URL_SIZE];
	/* `size` and `sha512` are those of the file at `url`. `unpacked_size`
	   is the size of the tar archive inside it. Sizes are in bytes. */
	uint64_t size;
	uint64_t unpacked_size;
	uint8_t sha512[AERON_UPDATE_SHA512_SIZE];
	/* The build doesn't run on a system older than this: a Windows version
	   and build, a macOS version, or a glibc version on Linux. "" means
	   that it runs on any system. */
	char min_os[AERON_UPDATE_NAME_SIZE];
	/* An updater can install the package only when it knows this version
	   of the install steps. */
	int updater;
	/* The build writes this version of the settings file. It is 0 when the
	   feed doesn't give it. */
	int config_version;
} AeronUpdatePackage;

/* Describes the build that a channel's feed offers. `commit`, `date` and
 * `notes_url` are "" when the feed doesn't give them. */
typedef struct AeronUpdateInfo {
	char channel[AERON_UPDATE_NAME_SIZE];
	/* A newer build has a higher number. */
	int64_t build;
	/* The game shows this name, such as "0.0.18". */
	char version[AERON_UPDATE_VERSION_SIZE];
	char commit[AERON_UPDATE_COMMIT_SIZE];
	char date[AERON_UPDATE_NAME_SIZE];
	/* Each line describes one change. A line has only printable ASCII
	   characters. */
	char notes[AERON_UPDATE_MAX_NOTES][AERON_UPDATE_NOTE_SIZE];
	int note_count;
	/* When it isn't "", this address starts with "https://". */
	char notes_url[AERON_UPDATE_URL_SIZE];
	/* `has_package` is false when the feed has no package for this
	   platform. `package` is then all zeros. */
	bool has_package;
	AeronUpdatePackage package;
} AeronUpdateInfo;

/* Identifies a build that is on the computer: the build that runs, the
 * build that is staged, or the build that the player can go back to. */
typedef struct AeronUpdateBuild {
	char channel[AERON_UPDATE_NAME_SIZE];
	/* A newer build has a higher number. */
	int64_t number;
	char version[AERON_UPDATE_VERSION_SIZE];
	/* `commit` and `date` are "" when they aren't known. */
	char commit[AERON_UPDATE_COMMIT_SIZE];
	char date[AERON_UPDATE_NAME_SIZE];
	/* The build writes this version of the settings file. It is 0 when it
	   isn't known. */
	int config_version;
} AeronUpdateBuild;

/* Returns the name of the platform that this code is built for, such as
 * "windows-x86_64", "linux-x86_64" or "macos-arm64". Returns "" on a
 * platform that it doesn't know. */
const char* AeronUpdate_Platform(void);

/*
 * How a game updates itself
 *
 * The game sets AeronConfig.update before Aeron_Init. The functions below
 * then work between Aeron_Init and Aeron_Shutdown:
 *
 * 1. AeronUpdate_Check reads a channel's feed.
 * 2. AeronUpdate_Stage downloads the build that the feed offers into the
 *    staging folder.
 * 3. Aeron_Shutdown installs the staged build: it exchanges it with the
 *    installed files and keeps the old files. If the game asked for a
 *    relaunch, the new build starts. Only one copy of the game may run for
 *    this. When another one runs, the build stays staged until a copy
 *    quits or starts alone.
 * 4. The new build calls AeronUpdate_Confirm once it runs well.
 *
 * Aeron_Init also installs a build that is still staged, and repairs an
 * install that was stopped halfway. When it changes the installed files,
 * it starts the program again and returns 0, and
 * Aeron_UpdateRelaunched returns 1. The game then ends without an error.
 *
 * When a new build starts three times without confirming, Aeron_Init asks
 * the player in a message box whether to go back to the build before.
 *
 * Aeron_Init copies the config. What the config points to must stay valid
 * until Aeron_Shutdown returns.
 */
typedef struct AeronUpdateConfig {
	/* A channel's feed is at `feed_url` followed by the channel's name.
	   `feed_url` starts with "https://" and ends with '/'. For tests, it
	   can be a folder of the computer that holds the feeds and the
	   packages. A feed from a folder still needs a valid signature. */
	const char* feed_url;
	/* Describes the build that runs. It needs `channel`, `number` and
	   `version`. */
	AeronUpdateBuild build;
	/* Lists the channels that the game can follow, with their keys. */
	const AeronUpdateChannel* channels;
	int channel_count;
	/* Aeron_Init gives these arguments to the program when it starts it
	   again. A game gives those that it got from main. */
	const char* const* args;
	int arg_count;
	/* Optional. It is called after a build was installed, with that build.
	   The game's files are closed then, and the program that runs is still
	   the one of the build before. */
	void (*after_swap)(void* user, const AeronUpdateBuild* installed);
	void* user;
} AeronUpdateConfig;

/* Returns 1 when Aeron_Init changed the installed files and started the
 * program again. */
int Aeron_UpdateRelaunched(void);

/* Tells whether the game can install an update by itself. With `info`, it
 * also tells whether this computer can install that build. `info` may be
 * NULL. */
AeronUpdateInstallStatus AeronUpdate_InstallStatus(const AeronUpdateInfo* info);

/* Downloads and reads the feed of `channel`, which must be one of the
 * config's channels. It blocks, so call it from a worker thread. It also
 * works when the game can't install an update, so that the game can tell
 * the player that there is one. */
AeronUpdateResult AeronUpdate_Check(const char* channel, AeronUpdateInfo* out);

/* Downloads the build that `info` describes and stages it. It blocks, so
 * call it from a worker thread. `progress` may be NULL. A build that was
 * staged before is replaced. */
AeronUpdateResult AeronUpdate_Stage(const AeronUpdateInfo* info, AeronUpdateProgress* progress);

/* Gives the build that is staged. Returns false when there is none. */
bool AeronUpdate_Staged(AeronUpdateBuild* out);

/* Gives the build that was installed before this one, which the player can
 * go back to. Returns false when there is none. */
bool AeronUpdate_Previous(AeronUpdateBuild* out);

/* Stages the previous build, so that Aeron_Shutdown installs it again. A
 * build that was staged is dropped. */
AeronUpdateResult AeronUpdate_StagePrevious(void);

/* Drops the staged build. */
void AeronUpdate_DiscardStaged(void);

/* Tells the updater that this build runs well. A game calls it after it
 * ran for a while, and when the player quits. Until then, the build counts
 * as one that may fail to start. */
void AeronUpdate_Confirm(void);

#ifdef __cplusplus
}
#endif

#endif /* AERON_UPDATE_H */
