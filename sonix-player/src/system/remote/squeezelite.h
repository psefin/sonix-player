#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef struct {
	bool online, playing, seekable;
	int position, duration;
	char title[256], artist[256], album[256], art[128];
} sq_track_t;

bool sq_available(void);
bool sq_enabled(void);
bool sq_transport(void);
int sq_rate(void);
void sq_audio_status(char *out, size_t size);
const char *sq_api_status(void);
bool sq_enable(bool on, const char *root);
void sq_track(sq_track_t *out);
bool sq_command(const char *action);
bool sq_take_art(void **data, size_t *len, char key[128]);

// Output snapshots are versioned so a tap cannot select a row that has moved.
typedef struct {
	char id[128], name[256];
	bool selected;
} sq_output_t;

typedef struct {
	unsigned revision;
	int count;
	bool missing, unsaved;
	sq_output_t *items;
} sq_outputs_t;

// Replaces the caller's zero-initialized snapshot only when it changes.
bool sq_outputs(sq_outputs_t *snapshot);
bool sq_select_output(unsigned revision, int index);

// Read-only queue for the active native output. Only subscribed while visible.
#define SQ_QUEUE_LIMIT 32
typedef struct {
	unsigned revision;
	int count; // -1 waiting, -2 unavailable
	struct { char title[192], artist[128]; } items[SQ_QUEUE_LIMIT];
} sq_queue_t;
void sq_queue_show(bool visible);
bool sq_queue_read(sq_queue_t *snapshot);
