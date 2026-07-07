#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "cJSON.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "gesture_motion.h"

static const char *TAG = "gesture_motion";

#define MOTION_HISTORY_SIZE 5
#define MOTION_MIN_FRAMES 4
#define MOTION_MIN_STEP_RATIO 0.18f
#define MOTION_MIN_TOTAL_RATIO 0.45f
#define MOTION_COOLDOWN_FRAMES 1
#define MOTION_SEQUENCE_MAX_GAP_FRAMES 3
#define HAND_POINT_COUNT 21
#define MOTION_FEATURE_COUNT (HAND_POINT_COUNT * 2)
#define DYNAMIC_TEMPLATE_FRAMES 3
#define DYNAMIC_LEARN_REPETITIONS 1
#define DYNAMIC_LEARN_FRAMES (DYNAMIC_TEMPLATE_FRAMES * DYNAMIC_LEARN_REPETITIONS)
#define DYNAMIC_TEMPLATE_MAX_DISTANCE 0.74f
#define TEMPLATE_MAX_FRAMES 3
#define TEMPLATE_NVS_NAMESPACE "gesture_tpl"
#define HELLO_TEMPLATE_NVS_KEY "hello"
#define THANKS_TEMPLATE_NVS_KEY "thanks"
#define EAT_TEMPLATE_NVS_KEY "eat"
#define TEMPLATE_STORAGE_VERSION 1

typedef struct {
    float x;
    float y;
    float size;
    gesture_id_t gesture_id;
    bool valid;
} motion_frame_t;

typedef struct {
    float feature[MOTION_FEATURE_COUNT];
    bool valid;
} motion_pose_t;

typedef struct {
    uint32_t version;
    uint32_t frame_count;
    motion_pose_t pose[TEMPLATE_MAX_FRAMES];
} stored_template_t;

static motion_frame_t s_history[MOTION_HISTORY_SIZE];
static motion_pose_t s_pose_history[MOTION_HISTORY_SIZE];
static int s_history_count;
static int s_history_next;
static motion_id_t s_last_motion = MOTION_NONE;
static int s_cooldown_frames;
static motion_pose_t s_hello_template[DYNAMIC_TEMPLATE_FRAMES];
static motion_pose_t s_thanks_template[DYNAMIC_TEMPLATE_FRAMES];
static motion_pose_t s_eat_template[DYNAMIC_TEMPLATE_FRAMES];
static float s_learning_accum[DYNAMIC_TEMPLATE_FRAMES][MOTION_FEATURE_COUNT];
static int s_hello_template_count;
static int s_thanks_template_count;
static int s_eat_template_count;
static bool s_hello_template_ready;
static bool s_thanks_template_ready;
static bool s_eat_template_ready;
static motion_id_t s_learning_motion = MOTION_NONE;
static int s_learning_count;

static void save_template_to_nvs(const char *key, const motion_pose_t *pose, int frame_count)
{
    if (frame_count <= 0 || frame_count > TEMPLATE_MAX_FRAMES) {
        ESP_LOGW(TAG, "skip saving template '%s': invalid frame count=%d", key, frame_count);
        return;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(TEMPLATE_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open NVS for gesture template failed: %s", esp_err_to_name(err));
        return;
    }

    stored_template_t stored = {
        .version = TEMPLATE_STORAGE_VERSION,
        .frame_count = (uint32_t)frame_count,
    };
    memcpy(stored.pose, pose, sizeof(motion_pose_t) * frame_count);

    err = nvs_set_blob(handle, key, &stored, sizeof(stored));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved gesture template '%s' to NVS", key);
    } else {
        ESP_LOGW(TAG, "save gesture template '%s' failed: %s", key, esp_err_to_name(err));
    }
}

static bool load_template_from_nvs(const char *key, motion_pose_t *pose, int frame_count)
{
    if (frame_count <= 0 || frame_count > TEMPLATE_MAX_FRAMES) {
        return false;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(TEMPLATE_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "open NVS for gesture template failed: %s", esp_err_to_name(err));
        }
        return false;
    }

    stored_template_t stored = {0};
    size_t required_size = sizeof(stored);
    err = nvs_get_blob(handle, key, &stored, &required_size);
    nvs_close(handle);

    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "load gesture template '%s' failed: %s", key, esp_err_to_name(err));
        }
        return false;
    }
    if (required_size != sizeof(stored) ||
        stored.version != TEMPLATE_STORAGE_VERSION ||
        stored.frame_count != (uint32_t)frame_count) {
        ESP_LOGW(TAG, "gesture template '%s' has incompatible format", key);
        return false;
    }

    memcpy(pose, stored.pose, sizeof(motion_pose_t) * frame_count);
    ESP_LOGI(TAG, "loaded gesture template '%s' from NVS", key);
    return true;
}

static void erase_template_from_nvs(const char *key)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(TEMPLATE_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return;
    }

    err = nvs_erase_key(handle, key);
    if (err == ESP_OK) {
        nvs_commit(handle);
        ESP_LOGI(TAG, "erased gesture template '%s' from NVS", key);
    }
    nvs_close(handle);
}

static bool dynamic_learning_accepts_frame(const motion_frame_t *frame, int frame_index)
{
    (void)frame_index;
    if (frame->valid && frame->size >= 28.0f) {
        return true;
    }

    return false;
}

static const char *motion_name(motion_id_t id)
{
    switch (id) {
    case MOTION_PALM_WAVE: return "PALM_WAVE";
    case MOTION_ONE_SHAKE: return "ONE_SHAKE";
    case MOTION_PALM_DOWN: return "PALM_DOWN";
    case MOTION_DYNAMIC_HELLO: return "DYNAMIC_HELLO";
    case MOTION_DYNAMIC_THANKS: return "DYNAMIC_THANKS";
    case MOTION_DYNAMIC_EAT: return "DYNAMIC_EAT";
    default: return "NONE";
    }
}

static const char *motion_meaning(motion_id_t id)
{
    switch (id) {
    case MOTION_PALM_WAVE: return "";
    case MOTION_ONE_SHAKE: return "NO";
    case MOTION_PALM_DOWN: return "DONE";
    case MOTION_DYNAMIC_HELLO: return "HELLO";
    case MOTION_DYNAMIC_THANKS: return "THANKS";
    case MOTION_DYNAMIC_EAT: return "EAT";
    default: return "";
    }
}

static const char *motion_speech(motion_id_t id)
{
    switch (id) {
    case MOTION_PALM_WAVE: return "";
    case MOTION_ONE_SHAKE: return "bu4";
    case MOTION_PALM_DOWN: return "cheng2";
    case MOTION_DYNAMIC_HELLO: return "你好";
    case MOTION_DYNAMIC_THANKS: return "谢谢";
    case MOTION_DYNAMIC_EAT: return "吃饭";
    default: return "";
    }
}

static motion_result_t make_result(motion_id_t id, float confidence)
{
    motion_result_t result = {
        .id = id,
        .name = motion_name(id),
        .meaning = motion_meaning(id),
        .speech = motion_speech(id),
        .confidence = confidence,
    };
    return result;
}

static bool get_number(const cJSON *object, const char *name, float *out_value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    *out_value = (float)item->valuedouble;
    return true;
}

static bool load_hand_point(const cJSON *hand_parts, int index, float *x_out, float *y_out)
{
    char key[4];
    snprintf(key, sizeof(key), "%d", index);

    const cJSON *node = cJSON_GetObjectItemCaseSensitive(hand_parts, key);
    if (!cJSON_IsObject(node)) {
        return false;
    }

    return get_number(node, "x", x_out) && get_number(node, "y", y_out);
}

static bool load_motion_pose(const cJSON *hand, motion_pose_t *pose)
{
    const cJSON *hand_parts = cJSON_GetObjectItemCaseSensitive(hand, "hand_parts");
    if (!cJSON_IsObject(hand_parts)) {
        return false;
    }

    float x[HAND_POINT_COUNT];
    float y[HAND_POINT_COUNT];
    for (int i = 0; i < HAND_POINT_COUNT; i++) {
        if (!load_hand_point(hand_parts, i, &x[i], &y[i])) {
            return false;
        }
    }

    float palm_scale = hypotf(x[9] - x[0], y[9] - y[0]);
    if (palm_scale < 10.0f) {
        return false;
    }

    for (int i = 0; i < HAND_POINT_COUNT; i++) {
        pose->feature[i * 2] = (x[i] - x[0]) / palm_scale;
        pose->feature[i * 2 + 1] = (y[i] - y[0]) / palm_scale;
    }
    pose->valid = true;
    return true;
}

static bool load_motion_frame(const cJSON *hand, gesture_result_t static_gesture,
                              motion_frame_t *frame)
{
    const cJSON *location = cJSON_GetObjectItemCaseSensitive(hand, "location");
    if (!cJSON_IsObject(location)) {
        return false;
    }

    float left = 0.0f;
    float top = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    if (!get_number(location, "left", &left) ||
        !get_number(location, "top", &top) ||
        !get_number(location, "width", &width) ||
        !get_number(location, "height", &height)) {
        return false;
    }

    if (width < 20.0f || height < 20.0f) {
        return false;
    }

    frame->x = left + width * 0.5f;
    frame->y = top + height * 0.5f;
    frame->size = fmaxf(width, height);
    frame->gesture_id = static_gesture.id;
    frame->valid = true;
    return true;
}

static motion_frame_t history_at(int index)
{
    int first = s_history_next - s_history_count;
    while (first < 0) {
        first += MOTION_HISTORY_SIZE;
    }
    return s_history[(first + index) % MOTION_HISTORY_SIZE];
}

static motion_pose_t pose_history_at(int index)
{
    int first = s_history_next - s_history_count;
    while (first < 0) {
        first += MOTION_HISTORY_SIZE;
    }
    return s_pose_history[(first + index) % MOTION_HISTORY_SIZE];
}

static bool all_recent_are(gesture_id_t gesture_id)
{
    for (int i = 0; i < s_history_count; i++) {
        motion_frame_t frame = history_at(i);
        if (!frame.valid || frame.gesture_id != gesture_id) {
            return false;
        }
    }
    return true;
}

static float pose_distance(const motion_pose_t *a, const motion_pose_t *b)
{
    float total = 0.0f;
    for (int i = 0; i < MOTION_FEATURE_COUNT; i++) {
        float diff = a->feature[i] - b->feature[i];
        total += diff * diff;
    }
    return sqrtf(total / MOTION_FEATURE_COUNT);
}

static bool history_matches_template(const motion_pose_t *template_pose, bool template_ready,
                                     float *out_confidence)
{
    if (!template_ready || s_history_count < DYNAMIC_TEMPLATE_FRAMES) {
        return false;
    }

    float total = 0.0f;
    int start = s_history_count - DYNAMIC_TEMPLATE_FRAMES;
    for (int i = 0; i < DYNAMIC_TEMPLATE_FRAMES; i++) {
        motion_pose_t pose = pose_history_at(start + i);
        if (!pose.valid || !template_pose[i].valid) {
            return false;
        }
        total += pose_distance(&pose, &template_pose[i]);
    }

    float average = total / DYNAMIC_TEMPLATE_FRAMES;
    if (average > DYNAMIC_TEMPLATE_MAX_DISTANCE) {
        return false;
    }

    *out_confidence = fmaxf(0.62f, 1.0f - average / DYNAMIC_TEMPLATE_MAX_DISTANCE);
    return true;
}

static motion_pose_t *learning_template(void)
{
    switch (s_learning_motion) {
    case MOTION_DYNAMIC_HELLO: return s_hello_template;
    case MOTION_DYNAMIC_THANKS: return s_thanks_template;
    case MOTION_DYNAMIC_EAT: return s_eat_template;
    default: return NULL;
    }
}

static void set_learning_template_ready(void)
{
    switch (s_learning_motion) {
    case MOTION_DYNAMIC_HELLO:
        s_hello_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_hello_template_ready = true;
        break;
    case MOTION_DYNAMIC_THANKS:
        s_thanks_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_thanks_template_ready = true;
        break;
    case MOTION_DYNAMIC_EAT:
        s_eat_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_eat_template_ready = true;
        break;
    default:
        break;
    }
}

static const char *learning_template_key(void)
{
    switch (s_learning_motion) {
    case MOTION_DYNAMIC_HELLO: return HELLO_TEMPLATE_NVS_KEY;
    case MOTION_DYNAMIC_THANKS: return THANKS_TEMPLATE_NVS_KEY;
    case MOTION_DYNAMIC_EAT: return EAT_TEMPLATE_NVS_KEY;
    default: return "";
    }
}

static void update_dynamic_learning(void)
{
    if (s_learning_motion == MOTION_NONE || s_history_count <= 0) {
        return;
    }

    motion_pose_t *target_template = learning_template();
    if (!target_template) {
        return;
    }

    motion_pose_t pose = pose_history_at(s_history_count - 1);
    if (!pose.valid) {
        return;
    }

    if (s_learning_count < DYNAMIC_LEARN_FRAMES) {
        int repeat_index = s_learning_count / DYNAMIC_TEMPLATE_FRAMES;
        int frame_index = s_learning_count % DYNAMIC_TEMPLATE_FRAMES;
        motion_frame_t frame = history_at(s_history_count - 1);

        if (!dynamic_learning_accepts_frame(&frame, frame_index)) {
            ESP_LOGI(TAG, "skip %s learning frame: gesture=%s size=%.0f expected visible hand",
                     motion_meaning(s_learning_motion),
                     gesture_name(frame.gesture_id), frame.size);
            return;
        }

        for (int i = 0; i < MOTION_FEATURE_COUNT; i++) {
            s_learning_accum[frame_index][i] += pose.feature[i];
        }

        s_learning_count++;
        ESP_LOGI(TAG, "learning %s template repeat %d/%d frame %d/%d",
                 motion_meaning(s_learning_motion),
                 repeat_index + 1, DYNAMIC_LEARN_REPETITIONS,
                 frame_index + 1, DYNAMIC_TEMPLATE_FRAMES);
    }

    if (s_learning_count >= DYNAMIC_LEARN_FRAMES) {
        for (int frame = 0; frame < DYNAMIC_TEMPLATE_FRAMES; frame++) {
            for (int i = 0; i < MOTION_FEATURE_COUNT; i++) {
                target_template[frame].feature[i] =
                    s_learning_accum[frame][i] / DYNAMIC_LEARN_REPETITIONS;
            }
            target_template[frame].valid = true;
        }
        ESP_LOGI(TAG, "%s dynamic template learned from %d repeat(s)",
                 motion_meaning(s_learning_motion), DYNAMIC_LEARN_REPETITIONS);
        set_learning_template_ready();
        save_template_to_nvs(learning_template_key(),
                             target_template,
                             DYNAMIC_TEMPLATE_FRAMES);
        s_learning_motion = MOTION_NONE;
        gesture_motion_reset();
    }
}

static float average_size(void)
{
    float total = 0.0f;
    for (int i = 0; i < s_history_count; i++) {
        total += history_at(i).size;
    }
    return s_history_count > 0 ? total / s_history_count : 1.0f;
}

static int count_x_direction_changes(float min_step)
{
    int changes = 0;
    int last_dir = 0;
    for (int i = 1; i < s_history_count; i++) {
        motion_frame_t prev = history_at(i - 1);
        motion_frame_t curr = history_at(i);
        float dx = curr.x - prev.x;
        int dir = 0;
        if (dx > min_step) {
            dir = 1;
        } else if (dx < -min_step) {
            dir = -1;
        }

        if (dir != 0) {
            if (last_dir != 0 && dir != last_dir) {
                changes++;
            }
            last_dir = dir;
        }
    }
    return changes;
}

static motion_id_t detect_motion(float *out_confidence)
{
    if (history_matches_template(s_hello_template, s_hello_template_ready, out_confidence)) {
        return MOTION_DYNAMIC_HELLO;
    }

    if (history_matches_template(s_thanks_template, s_thanks_template_ready, out_confidence)) {
        return MOTION_DYNAMIC_THANKS;
    }

    if (history_matches_template(s_eat_template, s_eat_template_ready, out_confidence)) {
        return MOTION_DYNAMIC_EAT;
    }

    if (s_history_count < MOTION_MIN_FRAMES) {
        return MOTION_NONE;
    }

    float scale = average_size();
    float min_step = scale * MOTION_MIN_STEP_RATIO;
    motion_frame_t first = history_at(0);
    motion_frame_t last = history_at(s_history_count - 1);

    if (all_recent_are(GESTURE_PALM)) {
        int x_changes = count_x_direction_changes(min_step);
        float dy = last.y - first.y;
        if (x_changes >= 1) {
            *out_confidence = 0.75f + 0.1f * x_changes;
            return MOTION_PALM_WAVE;
        }
        if (dy > scale * MOTION_MIN_TOTAL_RATIO) {
            *out_confidence = fminf(1.0f, dy / scale);
            return MOTION_PALM_DOWN;
        }
    }

    if (all_recent_are(GESTURE_ONE) && count_x_direction_changes(min_step) >= 1) {
        *out_confidence = 0.80f;
        return MOTION_ONE_SHAKE;
    }

    return MOTION_NONE;
}

void gesture_motion_reset(void)
{
    memset(s_history, 0, sizeof(s_history));
    memset(s_pose_history, 0, sizeof(s_pose_history));
    s_history_count = 0;
    s_history_next = 0;
}

void gesture_motion_reset_last_motion(void)
{
    s_last_motion = MOTION_NONE;
    s_cooldown_frames = 0;
}

void gesture_motion_load_templates(void)
{
    if (load_template_from_nvs(HELLO_TEMPLATE_NVS_KEY,
                               s_hello_template,
                               DYNAMIC_TEMPLATE_FRAMES)) {
        s_hello_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_hello_template_ready = true;
    }

    if (load_template_from_nvs(THANKS_TEMPLATE_NVS_KEY,
                               s_thanks_template,
                               DYNAMIC_TEMPLATE_FRAMES)) {
        s_thanks_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_thanks_template_ready = true;
    }

    if (load_template_from_nvs(EAT_TEMPLATE_NVS_KEY,
                               s_eat_template,
                               DYNAMIC_TEMPLATE_FRAMES)) {
        s_eat_template_count = DYNAMIC_TEMPLATE_FRAMES;
        s_eat_template_ready = true;
    }

    ESP_LOGI(TAG, "gesture templates ready: HELLO=%d THANKS=%d EAT=%d",
             s_hello_template_ready ? 1 : 0,
             s_thanks_template_ready ? 1 : 0,
             s_eat_template_ready ? 1 : 0);
}

static void start_learning_motion(motion_id_t motion)
{
    if (gesture_motion_is_learning_any()) {
        ESP_LOGI(TAG, "dynamic template learning already running");
        return;
    }

    motion_pose_t *target_template = NULL;
    switch (motion) {
    case MOTION_DYNAMIC_HELLO:
        target_template = s_hello_template;
        s_hello_template_count = 0;
        s_hello_template_ready = false;
        break;
    case MOTION_DYNAMIC_THANKS:
        target_template = s_thanks_template;
        s_thanks_template_count = 0;
        s_thanks_template_ready = false;
        break;
    case MOTION_DYNAMIC_EAT:
        target_template = s_eat_template;
        s_eat_template_count = 0;
        s_eat_template_ready = false;
        break;
    default:
        return;
    }

    memset(target_template, 0, sizeof(motion_pose_t) * DYNAMIC_TEMPLATE_FRAMES);
    memset(s_learning_accum, 0, sizeof(s_learning_accum));
    s_learning_motion = motion;
    s_learning_count = 0;
    gesture_motion_reset();
    ESP_LOGI(TAG, "%s dynamic template learning started", motion_meaning(motion));
}

void gesture_motion_start_learning_hello(void)
{
    start_learning_motion(MOTION_DYNAMIC_HELLO);
}

void gesture_motion_start_learning_thanks(void)
{
    start_learning_motion(MOTION_DYNAMIC_THANKS);
}

void gesture_motion_start_learning_eat(void)
{
    start_learning_motion(MOTION_DYNAMIC_EAT);
}

bool gesture_motion_hello_template_ready(void)
{
    return s_hello_template_ready && s_hello_template_count == DYNAMIC_TEMPLATE_FRAMES;
}

bool gesture_motion_thanks_template_ready(void)
{
    return s_thanks_template_ready && s_thanks_template_count == DYNAMIC_TEMPLATE_FRAMES;
}

bool gesture_motion_eat_template_ready(void)
{
    return s_eat_template_ready && s_eat_template_count == DYNAMIC_TEMPLATE_FRAMES;
}

bool gesture_motion_is_learning_hello(void)
{
    return s_learning_motion == MOTION_DYNAMIC_HELLO;
}

bool gesture_motion_is_learning_thanks(void)
{
    return s_learning_motion == MOTION_DYNAMIC_THANKS;
}

bool gesture_motion_is_learning_eat(void)
{
    return s_learning_motion == MOTION_DYNAMIC_EAT;
}

bool gesture_motion_is_learning_any(void)
{
    return s_learning_motion != MOTION_NONE;
}

motion_result_t gesture_motion_update(const cJSON *hand, gesture_result_t static_gesture)
{
    motion_frame_t frame = {0};
    motion_pose_t pose = {0};
    if (static_gesture.id == GESTURE_NONE &&
        !gesture_motion_is_learning_any() &&
        !s_hello_template_ready &&
        !s_thanks_template_ready &&
        !s_eat_template_ready) {
        return make_result(MOTION_NONE, 0.0f);
    }

    if (!cJSON_IsObject(hand) ||
        !load_motion_frame(hand, static_gesture, &frame) ||
        !load_motion_pose(hand, &pose)) {
        gesture_motion_reset();
        return make_result(MOTION_NONE, 0.0f);
    }

    s_history[s_history_next] = frame;
    s_pose_history[s_history_next] = pose;
    s_history_next = (s_history_next + 1) % MOTION_HISTORY_SIZE;
    if (s_history_count < MOTION_HISTORY_SIZE) {
        s_history_count++;
    }

    update_dynamic_learning();
    if (gesture_motion_is_learning_any()) {
        return make_result(MOTION_NONE, 0.0f);
    }

    if (s_cooldown_frames > 0) {
        s_cooldown_frames--;
        if (s_cooldown_frames == 0) {
            s_last_motion = MOTION_NONE;
        }
        return make_result(MOTION_NONE, 0.0f);
    }

    float confidence = 0.0f;
    motion_id_t motion = detect_motion(&confidence);
    if (motion != MOTION_NONE && motion != s_last_motion) {
        s_last_motion = motion;
        s_cooldown_frames = MOTION_COOLDOWN_FRAMES;
        ESP_LOGI(TAG, "motion=%s meaning=%s confidence=%.2f",
                 motion_name(motion), motion_meaning(motion), confidence);
        gesture_motion_reset();
        return make_result(motion, confidence);
    }

    if (motion == MOTION_NONE) {
        s_last_motion = MOTION_NONE;
    }
    return make_result(MOTION_NONE, 0.0f);
}
