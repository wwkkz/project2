#pragma once

#if __has_include("private_config.h")
#include "private_config.h"
#endif

// Baidu AI Cloud application credentials.
// Put real values in main/private_config.h. Do not commit secrets to Git.
#ifndef BAIDU_HAND_API_KEY
#define BAIDU_HAND_API_KEY     "YOUR_BAIDU_API_KEY"
#endif
#ifndef BAIDU_HAND_SECRET_KEY
#define BAIDU_HAND_SECRET_KEY  "YOUR_BAIDU_SECRET_KEY"
#endif

// Set to 1 to start periodic camera hand analysis after WiFi connects.
#define BAIDU_HAND_ENABLE_AUTO_TASK  1
#define BAIDU_HAND_INTERVAL_MS       1200
#define BAIDU_HAND_ERROR_BACKOFF_MS  5000

// First-pass dynamic gesture recognition from several cloud keypoint frames.
#define BAIDU_HAND_MOTION_ENABLE     1

// Learn the user's own dynamic EAT gesture only after pressing the web button.
// This avoids recording empty/wrong frames while the camera is still being aimed.
#define BAIDU_HAND_LEARN_EAT_ON_BOOT  0

// Speak once when a stable gesture is confirmed.
#define BAIDU_HAND_TTS_ENABLE        1
#define BAIDU_HAND_TTS_COOLDOWN_MS   3000

// Serial output for testing. Keep raw cloud JSON off so the monitor shows the
// recognition result clearly.
#define BAIDU_HAND_LOG_RAW_RESULT       0
#define BAIDU_HAND_SERIAL_RESULT_ENABLE 1
#define BAIDU_HAND_LOG_KEYPOINTS        0

// Keep serial logs focused on cloud hand recognition unless the TCP text
// receiver is needed.
#define APP_TCP_CLIENT_ENABLE        0
