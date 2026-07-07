#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "gesture_recognizer.h"

static const char *TAG = "gesture";

#define POINT_COUNT 21
#define MIN_POINT_SCORE 0.10f
#define STABLE_REQUIRED_COUNT 2
#define INDEX_THUMB_FAST_CONFIRM_CONFIDENCE 0.60f
#define INDEX_THUMB_LOW_CONF_REQUIRED_COUNT 2

static gesture_id_t s_last_candidate = GESTURE_NONE;
static gesture_id_t s_last_stable = GESTURE_NONE;
static int s_candidate_count = 0;

typedef struct {
    float x;
    float y;
    float score;
    bool valid;
} hand_point_t;

const char *gesture_name(gesture_id_t id)
{
    switch (id) {
    case GESTURE_PALM: return "PALM";
    case GESTURE_FIST: return "FIST";
    case GESTURE_ONE: return "ONE";
    case GESTURE_TWO: return "TWO";
    case GESTURE_THREE: return "THREE";
    case GESTURE_FOUR: return "FOUR";
    case GESTURE_THUMB_UP: return "THUMB_UP";
    case GESTURE_PHONE: return "PHONE";
    case GESTURE_INDEX_THUMB: return "INDEX_THUMB";
    default: return "NONE";
    }
}

const char *gesture_meaning(gesture_id_t id)
{
    switch (id) {
    case GESTURE_PALM: return "OPEN_HAND";
    case GESTURE_FIST: return "STOP";
    case GESTURE_ONE: return "ME";
    case GESTURE_TWO: return "YOU";
    case GESTURE_THREE: return "";
    case GESTURE_FOUR: return "HELP";
    case GESTURE_THUMB_UP: return "GOOD";
    case GESTURE_PHONE: return "CALL";
    case GESTURE_INDEX_THUMB: return "";
    default: return "";
    }
}

static const char *gesture_speech(gesture_id_t id)
{
    switch (id) {
    case GESTURE_PALM: return "";
    case GESTURE_FIST: return "ting2";
    case GESTURE_ONE: return "wo3";
    case GESTURE_TWO: return "ni3";
    case GESTURE_THREE: return "";
    case GESTURE_FOUR: return "bang1";
    case GESTURE_THUMB_UP: return "hao3";
    case GESTURE_PHONE: return "da3";
    case GESTURE_INDEX_THUMB: return "";
    default: return "";
    }
}

static float dist2d(const hand_point_t *a, const hand_point_t *b)
{
    float dx = a->x - b->x;
    float dy = a->y - b->y;
    return sqrtf(dx * dx + dy * dy);
}

static bool load_point(const cJSON *hand_parts, int index, hand_point_t *point)
{
    char key[4];
    snprintf(key, sizeof(key), "%d", index);

    const cJSON *node = cJSON_GetObjectItemCaseSensitive(hand_parts, key);
    if (!cJSON_IsObject(node)) {
        return false;
    }

    const cJSON *x = cJSON_GetObjectItemCaseSensitive(node, "x");
    const cJSON *y = cJSON_GetObjectItemCaseSensitive(node, "y");
    const cJSON *score = cJSON_GetObjectItemCaseSensitive(node, "score");
    if (!cJSON_IsNumber(x) || !cJSON_IsNumber(y)) {
        return false;
    }

    point->x = (float)x->valuedouble;
    point->y = (float)y->valuedouble;
    point->score = cJSON_IsNumber(score) ? (float)score->valuedouble : 1.0f;
    point->valid = point->score >= MIN_POINT_SCORE;
    return true;
}

static bool load_hand_points(const cJSON *hand, hand_point_t points[POINT_COUNT])
{
    const cJSON *hand_parts = cJSON_GetObjectItemCaseSensitive(hand, "hand_parts");
    if (!cJSON_IsObject(hand_parts)) {
        return false;
    }

    bool ok = true;
    int low_score_count = 0;
    memset(points, 0, sizeof(hand_point_t) * POINT_COUNT);
    for (int i = 0; i < POINT_COUNT; i++) {
        if (!load_point(hand_parts, i, &points[i])) {
            ok = false;
        } else if (!points[i].valid) {
            low_score_count++;
        }
    }
    if (ok && low_score_count > 0) {
        ESP_LOGI(TAG, "using hand points with %d low-score landmarks", low_score_count);
    }
    return ok;
}

static bool finger_extended_by_distance(const hand_point_t points[POINT_COUNT],
                                        int mcp, int pip, int dip, int tip,
                                        float palm_scale)
{
    float tip_to_wrist = dist2d(&points[tip], &points[0]);
    float pip_to_wrist = dist2d(&points[pip], &points[0]);
    float dip_to_wrist = dist2d(&points[dip], &points[0]);

    return tip_to_wrist > pip_to_wrist + 0.10f * palm_scale &&
           tip_to_wrist > dip_to_wrist + 0.05f * palm_scale &&
           dist2d(&points[tip], &points[mcp]) > 0.45f * palm_scale;
}

static bool thumb_extended(const hand_point_t points[POINT_COUNT], float palm_scale)
{
    float thumb_tip = dist2d(&points[4], &points[0]);
    float thumb_ip = dist2d(&points[3], &points[0]);
    float thumb_span = dist2d(&points[4], &points[5]);
    return thumb_tip > thumb_ip + 0.04f * palm_scale &&
           thumb_span > 0.40f * palm_scale;
}

static bool index_prominent(const hand_point_t points[POINT_COUNT], float palm_scale)
{
    float raised_margin = 0.12f * palm_scale;
    float index_to_wrist = dist2d(&points[8], &points[0]);
    float middle_to_wrist = dist2d(&points[12], &points[0]);
    float ring_to_wrist = dist2d(&points[16], &points[0]);
    float pinky_to_wrist = dist2d(&points[20], &points[0]);

    bool above_other_tips = points[8].y + raised_margin < points[12].y &&
                            points[8].y + raised_margin < points[16].y &&
                            points[8].y + raised_margin < points[20].y;
    bool farther_than_folded_fingers =
        index_to_wrist > middle_to_wrist + 0.10f * palm_scale &&
        index_to_wrist > ring_to_wrist + 0.10f * palm_scale &&
        index_to_wrist > pinky_to_wrist + 0.10f * palm_scale;

    return above_other_tips || farther_than_folded_fingers;
}

static bool non_index_fingers_below_index(const hand_point_t points[POINT_COUNT],
                                          float palm_scale)
{
    float margin = 0.12f * palm_scale;
    return points[12].y > points[8].y + margin &&
           points[16].y > points[8].y + margin &&
           points[20].y > points[8].y + margin;
}

gesture_result_t gesture_recognize_from_hand(const cJSON *hand)
{
    gesture_result_t result = {
        .id = GESTURE_NONE,
        .name = gesture_name(GESTURE_NONE),
        .meaning = gesture_meaning(GESTURE_NONE),
        .speech = gesture_speech(GESTURE_NONE),
        .confidence = 0.0f,
    };

    hand_point_t p[POINT_COUNT];
    if (!cJSON_IsObject(hand) || !load_hand_points(hand, p)) {
        return result;
    }

    float palm_scale = dist2d(&p[0], &p[9]);
    if (palm_scale < 20.0f) {
        return result;
    }

    bool thumb = thumb_extended(p, palm_scale);
    bool index = finger_extended_by_distance(p, 5, 6, 7, 8, palm_scale);
    bool middle = finger_extended_by_distance(p, 9, 10, 11, 12, palm_scale);
    bool ring = finger_extended_by_distance(p, 13, 14, 15, 16, palm_scale);
    bool pinky = finger_extended_by_distance(p, 17, 18, 19, 20, palm_scale);
    bool index_pose = index || index_prominent(p, palm_scale);
    bool index_only_shape = index_pose && non_index_fingers_below_index(p, palm_scale);

    int extended = (thumb ? 1 : 0) + (index_pose ? 1 : 0) + (middle ? 1 : 0) +
                   (ring ? 1 : 0) + (pinky ? 1 : 0);

    gesture_id_t id = GESTURE_NONE;
    if (thumb && index_only_shape) {
        id = GESTURE_INDEX_THUMB;
    } else if (!thumb && index_only_shape) {
        id = GESTURE_ONE;
    } else if (extended >= 5) {
        id = GESTURE_PALM;
    } else if (extended == 0) {
        id = GESTURE_FIST;
    } else if (!thumb && index_pose && !middle && !ring && !pinky) {
        id = GESTURE_ONE;
    } else if (thumb && index_pose && !middle && !ring && !pinky) {
        id = GESTURE_INDEX_THUMB;
    } else if (!thumb && index_pose && middle && !ring && !pinky) {
        id = GESTURE_TWO;
    } else if ((!thumb && index_pose && middle && ring && !pinky) ||
               (thumb && index_pose && middle && !ring && !pinky)) {
        id = GESTURE_THREE;
    } else if (!thumb && index_pose && middle && ring && pinky) {
        id = GESTURE_FOUR;
    } else if (thumb && !index_pose && !middle && !ring && !pinky) {
        id = GESTURE_THUMB_UP;
    } else if (thumb && !index_pose && !middle && !ring && pinky) {
        id = GESTURE_PHONE;
    }

    result.id = id;
    result.name = gesture_name(id);
    result.meaning = gesture_meaning(id);
    result.speech = gesture_speech(id);
    result.confidence = extended / 5.0f;

    ESP_LOGI(TAG, "fingers thumb=%d index=%d index_pose=%d middle=%d ring=%d pinky=%d -> %s",
             thumb, index, index_pose, middle, ring, pinky, result.name);
    return result;
}

gesture_result_t gesture_stabilize(gesture_result_t current)
{
    if (current.id == GESTURE_NONE) {
        gesture_stabilize_reset();
        gesture_result_t none = {
            .id = GESTURE_NONE,
            .name = gesture_name(GESTURE_NONE),
            .meaning = gesture_meaning(GESTURE_NONE),
            .speech = gesture_speech(GESTURE_NONE),
            .confidence = 0.0f,
        };
        return none;
    }

    if ((current.id == GESTURE_INDEX_THUMB || current.id == GESTURE_THUMB_UP) &&
        current.confidence >= INDEX_THUMB_FAST_CONFIRM_CONFIDENCE &&
        current.id != s_last_stable) {
        s_last_candidate = current.id;
        s_last_stable = current.id;
        s_candidate_count = STABLE_REQUIRED_COUNT;
        ESP_LOGI(TAG, "fast stable gesture=%s confidence=%.2f",
                 gesture_name(s_last_stable), current.confidence);
        return current;
    }

    if (current.id == s_last_candidate) {
        s_candidate_count++;
    } else {
        s_last_candidate = current.id;
        s_candidate_count = 1;
    }

    int required_count = STABLE_REQUIRED_COUNT;
    if ((current.id == GESTURE_INDEX_THUMB || current.id == GESTURE_THUMB_UP) &&
        current.confidence < INDEX_THUMB_FAST_CONFIRM_CONFIDENCE) {
        required_count = INDEX_THUMB_LOW_CONF_REQUIRED_COUNT;
    }

    if (current.id != GESTURE_NONE &&
        current.id != s_last_stable &&
        s_candidate_count >= required_count) {
        s_last_stable = current.id;
        ESP_LOGI(TAG, "stable gesture=%s", gesture_name(s_last_stable));
        return current;
    }

    gesture_result_t none = {
        .id = GESTURE_NONE,
        .name = gesture_name(GESTURE_NONE),
        .meaning = gesture_meaning(GESTURE_NONE),
        .speech = gesture_speech(GESTURE_NONE),
        .confidence = 0.0f,
    };
    return none;
}

void gesture_stabilize_reset(void)
{
    s_last_candidate = GESTURE_NONE;
    s_last_stable = GESTURE_NONE;
    s_candidate_count = 0;
}
