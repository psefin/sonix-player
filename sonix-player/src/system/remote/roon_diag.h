#pragma once
#include "src/system/core/logging.h"
#include "src/system/net/netdiag.h"

typedef enum {
	ROON_LOG_OFF, ROON_LOG_ARMED, ROON_LOG_WRITING, ROON_LOG_CARD, ROON_LOG_FAILED, ROON_LOG_WORKER
} roon_log_state_t;

typedef struct {
	netdiag_t net;
	log_sdio_t sdio;
	int kbps;
	char firmware[24];
	bool brcm;
} roon_diag_t;

// The receiver owns the sampling thread. Storage release waits for any
// outstanding append and disarms logging until the user opts in again.
void roon_diag_start(void);
void roon_diag_stop(void);
roon_diag_t roon_diag_get(void);
void roon_log_set(bool on);
roon_log_state_t roon_log_state(void);
void roon_log_release(void);
