#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef struct {
	bool online, playing, seekable;
	int position, duration;
	char title[256], artist[256], album[256], art[128];
} sq_track_t;

bool sq_available(void);
typedef enum { SQ_STANDARD, SQ_HIGH, SQ_MAXIMUM, SQ_MODES } sq_mode_t;
sq_mode_t sq_mode(void);
bool sq_enabled(void);
bool sq_transport(void);
int sq_rate(void);
int sq_buffer_ms(void);
void sq_audio_status(char *out, size_t size);
const char *sq_api_status(void);
bool sq_enable(bool on, const char *root, sq_mode_t mode);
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

// Native Roon Browse. Non-negative commands select a visible item.
#define SQ_PAGE_SIZE 16
enum { SQ_ROOT = -4, SQ_UP, SQ_PREV_PAGE, SQ_NEXT_PAGE };
typedef struct {
	unsigned revision;
	bool busy, failed;
	int level, offset, total, count;
	char title[192], message[256];
	struct {
		char title[192], subtitle[128];
		bool selectable, input, action;
	} items[SQ_PAGE_SIZE];
} sq_library_t;
bool sq_library_read(sq_library_t *out);
bool sq_browse(unsigned revision, int command, const char *input);
