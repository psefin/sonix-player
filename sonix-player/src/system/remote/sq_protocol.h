#pragma once
// Private native-endian pipe: {Hz, frames} then S32_LE stereo samples.
// Idle blocks have zero frames, so their first word can carry diagnostics.
enum sq_stage {
	SQ_DISCOVERY, SQ_CONNECTED, SQ_CONNECTING, SQ_HEADERS, SQ_BUFFERING,
	SQ_READY, SQ_TCP_ERROR, SQ_HTTP_ERROR, SQ_EMPTY, SQ_CODEC, SQ_DISCONNECTED,
	SQ_DAC_ERROR, SQ_WRITE_ERROR, SQ_EXITED, SQ_BUSY, SQ_IDLE,
	SQ_DECODING, SQ_WAIT_START, SQ_PREBUFFER, SQ_SCHEDULED, SQ_DECODE_ERROR, SQ_INVALID_PCM,
	SQ_PRIMING, SQ_REFILL, SQ_GAP_START, SQ_GAP_UPDATE
};
#define SQ_EVENT(stage, value) (0x80000000u | ((unsigned)(stage) << 16) | ((value) & 0xffffu))
// Non-empty blocks carry the decoded reserve in milliseconds above the frame count.
#define SQ_BLOCK(ms, frames) (((unsigned)(ms) << 16) | (frames))
