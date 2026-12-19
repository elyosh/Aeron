#ifndef AERON_UPDATE_STATE_H
#define AERON_UPDATE_STATE_H

/*
 * Reads and writes state.json in the staging folder. The file tells what
 * the staging folder holds, so that a game that starts or quits knows
 * whether a build is ready to install.
 */

#include "aeron/update.h"

typedef enum AeronUpdateStateKind {
	/* No build is ready. new/ may hold the files of a download that
	   stopped. The next download deletes them. */
	AERON_UPDATE_STATE_NONE,
	/* new/ holds a complete build. */
	AERON_UPDATE_STATE_STAGED,
} AeronUpdateStateKind;

typedef struct AeronUpdateState {
	AeronUpdateStateKind kind;
	/* Describes the build in new/ when `kind` is AERON_UPDATE_STATE_STAGED.
	   The file only keeps `channel`, `build`, `version`, `commit`, `date`
	   and `package.config_version`. The rest reads back as zero. */
	AeronUpdateInfo staged;
} AeronUpdateState;

/* Reads the state of the staging folder `folder`. A file that is missing
 * or can't be read gives AERON_UPDATE_STATE_NONE. */
void AeronUpdateState_Read(const char* folder, AeronUpdateState* out);

/* Writes the state of the staging folder `folder`, and makes the folder
 * when it is missing. The file is replaced in one step, so a crash never
 * leaves half of it. */
bool AeronUpdateState_Write(const char* folder, const AeronUpdateState* state);

#endif /* AERON_UPDATE_STATE_H */
