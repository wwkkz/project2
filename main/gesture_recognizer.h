#pragma once

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GESTURE_NONE = 0,
    GESTURE_PALM,
    GESTURE_FIST,
    GESTURE_ONE,
    GESTURE_TWO,
    GESTURE_THREE,
    GESTURE_FOUR,
    GESTURE_THUMB_UP,
    GESTURE_PHONE,
    GESTURE_INDEX_THUMB,
} gesture_id_t;

typedef struct {
    gesture_id_t id;
    const char *name;
    const char *meaning;
    const char *speech;
    float confidence;
} gesture_result_t;

gesture_result_t gesture_recognize_from_hand(const cJSON *hand);
gesture_result_t gesture_stabilize(gesture_result_t current);
void gesture_stabilize_reset(void);
const char *gesture_name(gesture_id_t id);
const char *gesture_meaning(gesture_id_t id);

#ifdef __cplusplus
}
#endif
