#pragma once
#include "squeezelite.h"

void roon_native_run(void);
void sq_publish(const sq_track_t *t, const char *status);
void sq_publish_art(const char *key, char *data, size_t len);
bool sq_pop(char action[32]);

// Single control worker owns the socket and all frames.
int roon_connect(void);
int roon_ready(int fd, int ms);
bool roon_send(int fd, unsigned opcode, const void *data, size_t len);
bool roon_receive(int fd, char **data, size_t *len);
