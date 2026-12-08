#ifndef AUDIO_CONFIG_H
#define AUDIO_CONFIG_H

#include "sl_si91x_i2s.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Shared I2S0 format for INMP441 (Mic) + MAX98357A (Speaker):
 *   Use 32-bit slots @ 16 kHz -> un-gated continuous BCLK = 64 * 16 kHz = 1.024 MHz,
 *   WS/LRC = 16.000 kHz. Both INMP441 and MAX98357A require un-gated 64-BCLK frames!
 */
#define AUDIO_I2S_INSTANCE               0U
#define AUDIO_I2S_SAMPLE_RATE            SL_I2S_SAMPLING_RATE_16000
#define AUDIO_I2S_RESOLUTION             SL_I2S_RESOLUTION_32
#define AUDIO_I2S_DATA_SIZE              SL_I2S_DATA_SIZE32

/** Number of 32-bit interleaved samples (L+R) per DMA buffer (256 words = 128 stereo frames = 8 ms @ 16 kHz) */
#define AUDIO_FRAME_SAMPLES              256U

/** Number of queued TX mono 16-bit PCM frames reserved statically in BSS (380 * 8 ms = 3040 ms jitter buffer) */
#define AUDIO_TX_QUEUE_DEPTH             380U

/** Pre-buffer threshold for long utterances (350 * 8 ms = 2800 ms) + safety stall flush (500 ms) */
#define AUDIO_TX_PREBUFFER_FRAMES        350U
#define AUDIO_TX_PREBUFFER_FLUSH_MS      500U

/** Only reset pre-buffer state after continuous queue emptiness (avoids mid-sentence pauses) */
#define AUDIO_TX_IDLE_RESET_MS           160U

/** Hold mic muted this long after last speaker frame to let DMA tail & room echo decay */
#define AUDIO_TX_MIC_HOLDOFF_MS          300U

/** Transfer type used for microphone RX */
#define AUDIO_I2S_RX_TRANSFER_TYPE       SL_I2S_RECEIVE

/** Set to 1 to play a ~1s 440 Hz test beep on boot to verify MAX98357A Speaker TX */
#define AUDIO_STARTUP_BEEP_ENABLE        0

/** Set to 1 to loop Mic I2S RX frames straight into Speaker I2S TX queue (overridden when GEMINI_LIVE_ENABLE=1) */
#define AUDIO_ENABLE_RX_TO_TX_LOOPBACK   0

/** Digital gain multiplier applied to mic loopback (<4x avoids acoustic self-oscillation on same PCB) */
#define AUDIO_MIC_LOOPBACK_GAIN          3
#define AUDIO_MIC_NOISE_GATE             70

/** Set to 1 to print RX/TX values on VCOM log (every AUDIO_DEBUG_LOG_EVERY_FRAMES frames) */
#define AUDIO_DEBUG_STATS_ENABLE         0
#define AUDIO_DEBUG_LOG_EVERY_FRAMES     1U

/** RTOS task stack sizes (bytes) & priorities */
#define WIFI_TASK_STACK_SIZE             3072U
#define WIFI_TASK_PRIORITY               osPriorityLow

#define I2S_RX_TASK_STACK_SIZE           2048U
#define I2S_RX_TASK_PRIORITY             osPriorityHigh

#define I2S_TX_TASK_STACK_SIZE           2048U
#define I2S_TX_TASK_PRIORITY             osPriorityHigh

#ifdef __cplusplus
}
#endif

#endif // AUDIO_CONFIG_H
