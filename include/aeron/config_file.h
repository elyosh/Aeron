#ifndef AERON_CONFIG_FILE_H
#define AERON_CONFIG_FILE_H

#include <stddef.h>
#include <stdint.h>

#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque parsed configuration document. */
typedef struct AeronConfigFile AeronConfigFile;
/* Opaque node inside a parsed configuration document. */
typedef struct AeronConfigNode AeronConfigNode;

#define AERON_CONFIG_ERROR_PATH_CAPACITY 512
#define AERON_CONFIG_ERROR_MESSAGE_CAPACITY 512

typedef enum AeronConfigErrorCode {
	AERON_CONFIG_ERROR_NONE = 0,
	AERON_CONFIG_ERROR_NOT_FOUND,
	AERON_CONFIG_ERROR_IO,
	AERON_CONFIG_ERROR_YAML_SYNTAX,
	AERON_CONFIG_ERROR_MULTIPLE_DOCUMENTS,
	AERON_CONFIG_ERROR_INVALID_ARGUMENT,
	AERON_CONFIG_ERROR_PATH_TYPE_CONFLICT,
	AERON_CONFIG_ERROR_OUT_OF_MEMORY
} AeronConfigErrorCode;

typedef struct AeronConfigError {
	AeronConfigErrorCode code;
	AeronVfsRoot         root;
	char                 path[AERON_CONFIG_ERROR_PATH_CAPACITY];
	int                  line;
	int                  column;
	char                 message[AERON_CONFIG_ERROR_MESSAGE_CAPACITY];
} AeronConfigError;

/* Runtime type assigned to a converted YAML node. */
typedef enum AeronConfigNodeType {
	AERON_CONFIG_NULL,
	AERON_CONFIG_BOOL,
	AERON_CONFIG_INT,
	AERON_CONFIG_FLOAT,
	AERON_CONFIG_STRING,
	AERON_CONFIG_MAP,
	AERON_CONFIG_SEQUENCE
} AeronConfigNodeType;

typedef struct AeronConfigValue AeronConfigValue;

typedef struct AeronConfigMapValue {
	const char*             key;
	const AeronConfigValue* value;
} AeronConfigMapValue;

/* Caller-owned recursive value descriptor used by SetValue. */
struct AeronConfigValue {
	AeronConfigNodeType type;

	union {
		int         bool_value;
		int64_t     int_value;
		double      float_value;
		const char* string_value;

		struct {
			const AeronConfigMapValue* entries;
			size_t                     count;
		} map;

		struct {
			const AeronConfigValue* values;
			size_t                  count;
		} sequence;
	} value;
};

/* Loads a single-document YAML file from the VFS and converts it to Aeron nodes. */
int  AeronConfigFile_LoadYaml(AeronVfs* vfs, AeronVfsRoot root, const char* path,
							  AeronConfigFile** out_config);
int  AeronConfigFile_LoadYamlEx(AeronVfs* vfs, AeronVfsRoot root, const char* path,
								AeronConfigFile** out_config, AeronConfigError* error);
/* Parses `size` bytes already read as a YAML document. `root` and `path` are where they came from, for the
 * nodes' sources and the messages. */
int  AeronConfigFile_LoadYamlMemory(AeronVfsRoot root, const char* path, const void* data, size_t size,
									AeronConfigFile** out_config, AeronConfigError* error);
int  AeronConfigFile_CreateMap(AeronVfsRoot root, const char* path, AeronConfigFile** out_config,
							   AeronConfigError* error);
int  AeronConfigFile_Clone(const AeronConfigFile* source, AeronConfigFile** out_config,
						   AeronConfigError* error);
int  AeronConfigFile_Overlay(const AeronConfigFile* base, const AeronConfigFile* overrides,
							 AeronConfigFile** out_config, AeronConfigError* error);
int  AeronConfigFile_SaveYaml(AeronVfs* vfs, const AeronConfigFile* config, AeronConfigError* error);
int  AeronConfigFile_SerializeYaml(const AeronConfigFile* config, char** out_data, size_t* out_size,
								   AeronConfigError* error);
/* Writes the document with libyaml. Maps and lists are in block style, except a map or a list that fits on
 * one line in flow style, which is written so: [3, 4], {of: source, scale: 3}. The maps and lists less deep
 * than `block_depth` (the root is at depth 0), and the lists of maps, are always in block style. A string is
 * quoted only when its plain text would read back as another type, and a float always has a decimal point or
 * an exponent. Free the text with AeronConfigFile_FreeSerialized. */
int  AeronConfigFile_SerializeYamlStyled(const AeronConfigFile* config, int block_depth, char** out_data,
										 size_t* out_size, AeronConfigError* error);
void AeronConfigFile_FreeSerialized(char* data);
/* Destroys a parsed configuration document and all child nodes. */
void AeronConfigFile_Destroy(AeronConfigFile* config);

int AeronConfigFile_SetNull(AeronConfigFile* config, const char* path, AeronConfigError* error);
int AeronConfigFile_SetBool(AeronConfigFile* config, const char* path, int value, AeronConfigError* error);
int AeronConfigFile_SetInt(AeronConfigFile* config, const char* path, int64_t value, AeronConfigError* error);
int AeronConfigFile_SetFloat(AeronConfigFile* config, const char* path, double value,
							 AeronConfigError* error);
int AeronConfigFile_SetString(AeronConfigFile* config, const char* path, const char* value,
							  AeronConfigError* error);
int AeronConfigFile_SetValue(AeronConfigFile* config, const char* path, const AeronConfigValue* value,
							 AeronConfigError* error);
int AeronConfigFile_Remove(AeronConfigFile* config, const char* path, AeronConfigError* error);

/* Returns the root node of a parsed document, or NULL for a NULL config. */
const AeronConfigNode* AeronConfigFile_Root(const AeronConfigFile* config);
/* Resolves a dotted/indexed path such as "video.modes[0]" from the root node. */
const AeronConfigNode* AeronConfigFile_GetNode(const AeronConfigFile* config, const char* path);
/* Returns nonzero if a dotted/indexed path resolves to a node. */
int AeronConfigFile_Has(const AeronConfigFile* config, const char* path);

/* Returns a string node value at path, or fallback when missing or not a string. */
const char* AeronConfigFile_GetString(const AeronConfigFile* config, const char* path, const char* fallback);
/* Returns a bool node value at path, or fallback when missing or not a bool. */
int AeronConfigFile_GetBool(const AeronConfigFile* config, const char* path, int fallback);
/* Returns an int node value at path, or fallback when missing or not an int. */
int64_t AeronConfigFile_GetInt(const AeronConfigFile* config, const char* path, int64_t fallback);
/* Returns a float or int node value at path as double, or fallback otherwise. */
double AeronConfigFile_GetFloat(const AeronConfigFile* config, const char* path, double fallback);

/* Returns a node's runtime type; NULL nodes report AERON_CONFIG_NULL. */
AeronConfigNodeType AeronConfigNode_Type(const AeronConfigNode* node);
/* Returns the one-based YAML line number for a node, or zero when unavailable. */
int AeronConfigNode_Line(const AeronConfigNode* node);
/* Returns the one-based YAML column number for a node, or zero when unavailable. */
int AeronConfigNode_Column(const AeronConfigNode* node);
/* Returns the source VFS root and path retained by a loaded or cloned node. */
AeronVfsRoot AeronConfigNode_SourceRoot(const AeronConfigNode* node);
const char*  AeronConfigNode_SourcePath(const AeronConfigNode* node);

/* Returns a string node value, or fallback when node is NULL or not a string. */
const char* AeronConfigNode_String(const AeronConfigNode* node, const char* fallback);
/* Returns a bool node value, or fallback when node is NULL or not a bool. */
int AeronConfigNode_Bool(const AeronConfigNode* node, int fallback);
/* Returns an int node value, or fallback when node is NULL or not an int. */
int64_t AeronConfigNode_Int(const AeronConfigNode* node, int64_t fallback);
/* Returns a float or int node value as double, or fallback otherwise. */
double AeronConfigNode_Float(const AeronConfigNode* node, double fallback);

/* Returns the number of entries in a map node, or zero for non-map nodes. */
size_t AeronConfigNode_MapCount(const AeronConfigNode* node);
/* Returns the key at index in a map node, or NULL when out of range or not a map. */
const char* AeronConfigNode_MapKeyAt(const AeronConfigNode* node, size_t index);
/* Returns the value at index in a map node, or NULL when out of range or not a map. */
const AeronConfigNode* AeronConfigNode_MapValueAt(const AeronConfigNode* node, size_t index);
/* Returns the map value for key, or NULL when missing or not a map. */
const AeronConfigNode* AeronConfigNode_MapGet(const AeronConfigNode* node, const char* key);

/* Returns the number of items in a sequence node, or zero for non-sequence nodes. */
size_t AeronConfigNode_SequenceCount(const AeronConfigNode* node);
/* Returns the item at index in a sequence node, or NULL when out of range or not a sequence. */
const AeronConfigNode* AeronConfigNode_SequenceGet(const AeronConfigNode* node, size_t index);

/* What the text of a plain (unquoted) scalar reads as: AERON_CONFIG_NULL, _BOOL, _INT, _FLOAT or _STRING. */
AeronConfigNodeType AeronConfig_PlainScalarType(const char* text, size_t length);
/* Writes the shortest text that reads back as `value`, with a decimal point or an exponent. A double that
 * holds a float exactly only has to read back as that float, so 0.3f is written 0.3. Returns 0 if it doesn't
 * fit. */
int AeronConfig_FormatFloat(char* text, size_t capacity, double value);

/* ---- edits on nodes, in place ----
 * Unlike the AeronConfigFile_Set* functions, which replace the whole tree, these keep every other node where
 * it is. A detached node (from Create, Copy or a Take function) belongs to its caller until a map or a list
 * takes it; the functions that take a node give it the source of its new parent. They return 0 on failure,
 * and then the caller still owns the node it passed. */
AeronConfigNode* AeronConfigFile_MutableRoot(AeronConfigFile* config);
/* A new detached node made from `value`. */
AeronConfigNode* AeronConfigNode_Create(const AeronConfigValue* value);
/* A detached deep copy, with no line or column. */
AeronConfigNode* AeronConfigNode_Copy(const AeronConfigNode* node);
/* Frees a detached node. */
void AeronConfigNode_Free(AeronConfigNode* node);
/* Replaces what `node` holds with `value`, any type, keeping the node itself. */
int              AeronConfigNode_SetValue(AeronConfigNode* node, const AeronConfigValue* value);
AeronConfigNode* AeronConfigNode_MapValueAtMutable(AeronConfigNode* map, size_t index);
AeronConfigNode* AeronConfigNode_SequenceGetMutable(AeronConfigNode* list, size_t index);
/* The index of `key` in a map, or SIZE_MAX. */
size_t AeronConfigNode_MapFindIndex(const AeronConfigNode* map, const char* key);
/* Sets `key` to `value`, which the map takes: in its place when the key exists, else at the end. */
int AeronConfigNode_MapSet(AeronConfigNode* map, const char* key, AeronConfigNode* value);
/* Inserts a new key at `index`. Fails when the key exists. */
int AeronConfigNode_MapInsertAt(AeronConfigNode* map, size_t index, const char* key, AeronConfigNode* value);
/* Removes an entry, without removing the map when it becomes empty. */
int AeronConfigNode_MapRemoveAt(AeronConfigNode* map, size_t index);
/* Renames an entry's key. Fails when another entry has that key. */
int AeronConfigNode_MapRenameAt(AeronConfigNode* map, size_t index, const char* key);
int AeronConfigNode_MapMove(AeronConfigNode* map, size_t from, size_t to);
/* Removes an entry and gives its value back, detached. */
AeronConfigNode* AeronConfigNode_MapTakeAt(AeronConfigNode* map, size_t index);
int AeronConfigNode_SequenceInsertAt(AeronConfigNode* list, size_t index, AeronConfigNode* value);
/* Replaces the item at `index`, which is freed. */
int AeronConfigNode_SequenceSetAt(AeronConfigNode* list, size_t index, AeronConfigNode* value);
int AeronConfigNode_SequenceRemoveAt(AeronConfigNode* list, size_t index);
int AeronConfigNode_SequenceMove(AeronConfigNode* list, size_t from, size_t to);
/* Removes an item and gives it back, detached. */
AeronConfigNode* AeronConfigNode_SequenceTakeAt(AeronConfigNode* list, size_t index);

#ifdef __cplusplus
}
#endif

#endif
