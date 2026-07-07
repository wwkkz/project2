#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BAIDU_HAND_OVERLAY_POINTS 21

typedef struct {
    int x;
    int y;
    float score;
    bool valid;
} baidu_hand_overlay_point_t;

typedef struct {
    bool has_hand;
    int hand_count;
    int64_t updated_us;
    char gesture[24];
    char meaning[24];
    char final_gesture[24];
    char final_meaning[24];
    float confidence;
    float final_confidence;
    int box_left;
    int box_top;
    int box_width;
    int box_height;
    baidu_hand_overlay_point_t points[BAIDU_HAND_OVERLAY_POINTS];
} baidu_hand_overlay_t;

esp_err_t baidu_hand_analyze_current_frame(void);
void baidu_hand_start(void);
void baidu_hand_get_overlay(baidu_hand_overlay_t *out_overlay);

#ifdef __cplusplus
}
#endif
