#ifndef AERON_UPDATE_STATE_H
#define AERON_UPDATE_STATE_H

/*
 * Reads and writes state.json in the staging folder. The file tells what
 * the staging folder holds and how far an install is, so that a game that
 * starts or quits knows what to do next.
 */

#include "aeron/update.h"
#include "names.h"

typedef enum AeronUpdateStateKind {
	/* No build is ready. new/ may hold the files of a download that
	   stopped. The next download deletes them. */
	AERON_UPDATE_STATE_NONE,
	/* new/ holds a complete build. */
	AERON_UPDATE_STATE_STAGED,
	/* The installed files are being exchanged with the build in new/. A
	   game that finds this state when it starts was stopped in the middle,
	   and finishes or undoes the moves. */
	AERON_UPDATE_STATE_SWAPPING,
	/* The build that was in new/ is installed, and it hasn't confirmed yet
	   that it starts. */
	AERON_UPDATE_STATE_APPLIED,
} AeronUpdateStateKind;

/* Each build has the names of at most AERON_UPDATE_MAX_NAMES entries. */
#define AERON_UPDATE_STATE_MAX_MOVES (2 * AERON_UPDATE_MAX_NAMES)

/* Names one entry at the top of the install folder that a swap moves.
 * `is_old` is true when the build that is replaced has the entry, and
 * `is_new` when the build that is installed has it. */
typedef struct AeronUpdateStateMove {
	char name[AERON_UPDATE_FILE_NAME_SIZE];
	bool is_old;
	bool is_new;
} AeronUpdateStateMove;

typedef struct AeronUpdateState {
	AeronUpdateStateKind kind;
	/* Describes the build that is in new/ when it is staged, that is being
	   installed during a swap, and that was installed when the state is
	   applied. */
	AeronUpdateBuild staged;
	/* Describes the build in previous/, which the player can go back to.
	   During a swap it is the build that is being replaced. */
	bool has_previous;
	AeronUpdateBuild previous;
	/* Counts how many times an applied build started without confirming. */
	int starts;
	/* Says why the last swap failed, or "". */
	char error[256];
	/* The swap writes its moves before it makes them. */
	AeronUpdateStateMove moves[AERON_UPDATE_STATE_MAX_MOVES];
	int move_count;
} AeronUpdateState;

/* Reads the state of the staging folder `folder`. A file that is missing
 * or can't be read gives AERON_UPDATE_STATE_NONE. */
void AeronUpdateState_Read(const char* folder, AeronUpdateState* out);

/* Writes the state of the staging folder `folder`, and makes the folder
 * when it is missing. The file is replaced in one step, so a crash never
 * leaves half of it. */
bool AeronUpdateState_Write(const char* folder, const AeronUpdateState* state);

#endif /* AERON_UPDATE_STATE_H */
