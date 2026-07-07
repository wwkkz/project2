#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void tts_init(void);
void tts_speak(const char *text);
void tts_sine_test(void);

#ifdef __cplusplus
}
#endif
