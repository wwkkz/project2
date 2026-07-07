#pragma once

#include <stdbool.h>
#include "cJSON.h"
#include "gesture_recognizer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOTION_NONE = 0,
    MOTION_PALM_WAVE,
    MOTION_ONE_SHAKE,
    MOTION_PALM_DOWN,
    MOTION_DYNAMIC_HELLO,
    MOTION_DYNAMIC_THANKS,
    MOTION_DYNAMIC_EAT,
} motion_id_t;

typedef struct {
    motion_id_t id;
    const char *name;
    const char *meaning;
    const char *speech;
    float confidence;
} motion_result_t;

motion_result_t gesture_motion_update(const cJSON *hand, gesture_result_t static_gesture);
void gesture_motion_reset(void);
void gesture_motion_reset_last_motion(void);
void gesture_motion_load_templates(void);
void gesture_motion_start_learning_hello(void);
void gesture_motion_start_learning_thanks(void);
void gesture_motion_start_learning_eat(void);
bool gesture_motion_is_learning_hello(void);
bool gesture_motion_is_learning_thanks(void);
bool gesture_motion_is_learning_eat(void);
bool gesture_motion_is_learning_any(void);
bool gesture_motion_hello_template_ready(void);
bool gesture_motion_thanks_template_ready(void);
bool gesture_motion_eat_template_ready(void);

#ifdef __cplusplus
}
#endif
