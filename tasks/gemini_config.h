#ifndef GEMINI_CONFIG_H
#define GEMINI_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

/** Set to 1 to enable Gemini Live API client (streams INMP441 mic -> Gemini -> MAX98357A speaker) */
#define GEMINI_LIVE_ENABLE             1

/** Google Gemini API Key (replace with your key from Google AI Studio before flashing) */
#define GEMINI_API_KEY                 "YOUR_GEMINI_API_KEY"

/** Google Gemini Live API WebSocket endpoint (v1beta) */
#define GEMINI_HOST                    "generativelanguage.googleapis.com"
#define GEMINI_PORT                    443U
#define GEMINI_WS_PATH_PREFIX          "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key="
#define GEMINI_MODEL                   "models/gemini-2.5-flash-native-audio-preview-12-2025"
#define GEMINI_SYSTEM_INSTRUCTION      "You are a helpful voice assistant running on a microcontroller board. Answer clearly and naturally in 1 to 2 short sentences (around 15 words max, under 5 seconds of speech)."

/** Audio stream rates: Mic sends 16 kHz PCM; Gemini outputs 24 kHz PCM (resampled 3:2 to 16 kHz I2S TX) */
#define GEMINI_INPUT_SAMPLE_RATE       16000U
#define GEMINI_OUTPUT_SAMPLE_RATE      24000U

/** 320 mono samples @ 16 kHz = 20 ms chunk (640 PCM bytes -> 856 Base64 chars, fits single 1024B TLS write) */
#define GEMINI_MIC_CHUNK_SAMPLES       320U

/** TLS certificate credential index used in NWP Flash/RAM */
#define GEMINI_TLS_CERT_INDEX          0U

/** RTOS stream buffer & task configuration */
#define GEMINI_MIC_STREAM_BYTES        4096U
#define GEMINI_WS_RX_STREAM_BYTES      20480U
#define GEMINI_TX_TASK_STACK_SIZE      4096U
#define GEMINI_RX_TASK_STACK_SIZE      3072U
#define GEMINI_TX_TASK_PRIORITY        osPriorityNormal
#define GEMINI_RX_TASK_PRIORITY        osPriorityAboveNormal

#ifdef __cplusplus
}
#endif

#endif // GEMINI_CONFIG_H
