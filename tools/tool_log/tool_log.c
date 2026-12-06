#include "tool_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LINE_CAPACITY 4096

#if defined(_MSC_VER) && !defined(__clang__)
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL _Thread_local
#endif

static ToolLogSink g_sink;
static void* g_sink_user;
static int g_details;

/* The lines that this thread holds. */
typedef struct Held {
	int holding;
	int messages; /* warnings and errors */
	char** lines;
	ToolLogLevel* levels;
	size_t count, capacity;
} Held;

static THREAD_LOCAL Held t_held;

void ToolLog_SetSink(ToolLogSink sink, void* user) {
	g_sink = sink;
	g_sink_user = user;
}

void ToolLog_SetDetails(int on) { g_details = on; }

int ToolLog_Details(void) { return g_details; }

void ToolLog_WriteV(ToolLogLevel level, const char* format, va_list args) {
	/* One more byte for the newline that stderr gets. */
	char line[LINE_CAPACITY + 1];
	if (level == TOOL_LOG_DETAIL && !g_details)
		return;
	int length = vsnprintf(line, LINE_CAPACITY, format, args);
	if (length < 0)
		return;
	if (length >= LINE_CAPACITY)
		length = LINE_CAPACITY - 1;
	Held* held = &t_held;
	if (held->holding) {
		if (held->count == held->capacity) {
			const size_t capacity = held->capacity ? 2 * held->capacity : 16;
			char** lines = realloc(held->lines, capacity * sizeof *lines);
			if (lines)
				held->lines = lines;
			ToolLogLevel* levels = realloc(held->levels, capacity * sizeof *levels);
			if (levels)
				held->levels = levels;
			if (lines && levels)
				held->capacity = capacity;
		}
		char* copy = held->count < held->capacity ? malloc((size_t)length + 1) : NULL;
		if (copy) {
			memcpy(copy, line, (size_t)length + 1);
			held->lines[held->count] = copy;
			held->levels[held->count++] = level;
			held->messages += level >= TOOL_LOG_WARNING;
			return;
		}
	}
	if (g_sink) {
		g_sink(g_sink_user, level, line);
		return;
	}
	line[length] = '\n';
	line[length + 1] = '\0';
	fputs(line, stderr);
}

void ToolLog_Write(ToolLogLevel level, const char* format, ...) {
	va_list args;
	va_start(args, format);
	ToolLog_WriteV(level, format, args);
	va_end(args);
}

void ToolLog_Hold(void) { t_held.holding = 1; }

int ToolLog_HeldMessages(void) { return t_held.messages; }

void ToolLog_Release(void) {
	Held* held = &t_held;
	held->holding = 0;
	for (size_t i = 0; i < held->count; ++i) {
		ToolLog_Write(held->levels[i], "%s", held->lines[i]);
		free(held->lines[i]);
	}
	free(held->lines);
	free(held->levels);
	memset(held, 0, sizeof *held);
}
