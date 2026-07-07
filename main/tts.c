/**
 * TTS + I2S audio output
 *
 * TTS:   voice_data 分区 mmap → esp_tts_voice_set_init (0 PSRAM)
 * Audio: PCM → I2S → MAX98357 DAC → GSPK2307P 扬声器
 *
 * I2S pinout:
 *   GPIO1 = LRCK  → MAX98357 pin 14
 *   GPIO2 = BCLK  → MAX98357 pin 16
 *   GPIO3 = DIN   → MAX98357 pin 1
 */

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_tts.h"
#include "esp_tts_voice_xiaole.h"
#include "driver/i2s_std.h"
#include "tts.h"

static const char *TAG = "tts";

static esp_tts_handle_t           s_tts      = NULL;
static esp_partition_mmap_handle_t s_mmap     = 0;
static const void                *s_mmap_ptr = NULL;
static i2s_chan_handle_t          s_i2s_tx   = NULL;
static int                        s_sample_rate = 16000;
static SemaphoreHandle_t          s_tts_mutex = NULL;

#define TTS_STEREO_SAMPLES_MAX 512
#define TTS_VOLUME_PERCENT 60
#define TTS_TAIL_SILENCE_MS 300

static short s_stereo_buffer[TTS_STEREO_SAMPLES_MAX * 2];

static void i2s_write_silence_ms(int ms)
{
    if (!s_i2s_tx || ms <= 0) {
        return;
    }

    memset(s_stereo_buffer, 0, sizeof(s_stereo_buffer));
    int remaining = (s_sample_rate * ms) / 1000;
    while (remaining > 0) {
        int batch = remaining;
        if (batch > TTS_STEREO_SAMPLES_MAX) {
            batch = TTS_STEREO_SAMPLES_MAX;
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_i2s_tx,
                                          s_stereo_buffer,
                                          batch * 2 * sizeof(short),
                                          &written,
                                          pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "I2S silence write failed: %s", esp_err_to_name(err));
            return;
        }
        remaining -= batch;
    }
}

static bool is_safe_pinyin_text(const char *text)
{
    bool has_tone_digit = false;
    for (const char *p = text; *p; p++) {
        if (*p >= 'a' && *p <= 'z') {
            continue;
        }
        if (*p >= '1' && *p <= '5') {
            has_tone_digit = true;
            continue;
        }
        if (*p == ' ') {
            continue;
        }
        return false;
    }
    return has_tone_digit;
}

static bool is_known_safe_pinyin(const char *text)
{
    static const char *const known[] = {
        "hao3", "ting2", "wo3", "ni3", "xie4", "bang1", "da3", "bu4", "cheng2",
        "yi1", "er4", "san1", "si4", "chi1 fan4",
    };

    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(text, known[i]) == 0) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------
// I2S 初始化
// ---------------------------------------------------------------
static void i2s_init(int sample_rate)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_2,
            .ws   = GPIO_NUM_1,
            .dout = GPIO_NUM_3,
            .din  = I2S_GPIO_UNUSED,
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_i2s_tx, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_i2s_tx));
    ESP_LOGI(TAG, "I2S ready: sample_rate=%d Hz, BCLK=%d Hz",
             sample_rate, sample_rate * 64);
}

// ---------------------------------------------------------------
// mmap
// ---------------------------------------------------------------
static const void *model_mmap(const char *label, size_t *out_size)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, label);
    if (!part) { ESP_LOGE(TAG, "Partition '%s' not found", label); return NULL; }
    ESP_LOGI(TAG, "Found '%s': addr=0x%lx, size=%lu KiB",
             label, part->address, part->size / 1024);
    ESP_ERROR_CHECK(esp_partition_mmap(
        part, 0, part->size, ESP_PARTITION_MMAP_DATA, &s_mmap_ptr, &s_mmap));
    if (out_size) *out_size = part->size;
    return s_mmap_ptr;
}

// ---------------------------------------------------------------
// TTS 初始化
// ---------------------------------------------------------------
void tts_init(void)
{
    if (!s_tts_mutex) {
        s_tts_mutex = xSemaphoreCreateMutex();
    }

    const void *voice_data = model_mmap("voice_data", NULL);
    if (!voice_data) return;

    esp_tts_voice_t *voice = esp_tts_voice_set_init(
        (esp_tts_voice_t *)&esp_tts_voice_xiaole, (void *)voice_data);
    if (!voice) { ESP_LOGE(TAG, "Voice set init failed"); return; }

    s_sample_rate = voice->sample_rate;
    ESP_LOGI(TAG, "Voice '%s': format=%s, rate=%d Hz, bits=%d, syll=%d",
             voice->voice_name, voice->format,
             voice->sample_rate, voice->bit_width, voice->syll_num);

    s_tts = esp_tts_create(voice);
    if (!s_tts) { ESP_LOGE(TAG, "TTS create failed"); return; }

    i2s_init(16000);
    ESP_LOGI(TAG, "TTS ready!");
}

// ---------------------------------------------------------------
// 合成 + 播放
// ---------------------------------------------------------------
void tts_speak(const char *text)
{
    if (!text || !text[0]) return;
    if (!s_tts) { ESP_LOGE(TAG, "TTS not initialized"); return; }
    if (*text >= 'a' && *text <= 'z' &&
        (!is_safe_pinyin_text(text) || !is_known_safe_pinyin(text))) {
        ESP_LOGE(TAG, "Unsafe pinyin text, skip: %s", text);
        return;
    }
    if (s_tts_mutex && xSemaphoreTake(s_tts_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "TTS busy, skip: %s", text);
        return;
    }

    ESP_LOGI(TAG, "Speaking: %s", text);

    // 重置流状态，避免残留
    esp_tts_stream_reset(s_tts);

    int ok;
    if (*text >= 'a' && *text <= 'z') {
        // 拼音输入，如 "xi4 tong3"
        ok = esp_tts_parse_pinyin(s_tts, text);
    } else {
        ok = esp_tts_parse_chinese(s_tts, text);
    }
    if (ok == 0) {
        ESP_LOGE(TAG, "Parse failed: %s", text);
        if (s_tts_mutex) {
            xSemaphoreGive(s_tts_mutex);
        }
        return;
    }
    ESP_LOGI(TAG, "Parse done, streaming...");

    int total = 0;
    int chunk = 0;
    while (1) {
        int len = 0;
        short *pcm = esp_tts_stream_play(s_tts, &len, 5);
        if (len == 0 || pcm == NULL) break;
        int offset = 0;
        while (offset < len) {
            int batch = len - offset;
            if (batch > TTS_STEREO_SAMPLES_MAX) {
                batch = TTS_STEREO_SAMPLES_MAX;
            }
            for (int i = 0; i < batch; i++) {
                int sample32 = ((int)pcm[offset + i] * TTS_VOLUME_PERCENT) / 100;
                short sample = (short)sample32;
                s_stereo_buffer[i * 2] = sample;
                s_stereo_buffer[i * 2 + 1] = sample;
            }
            size_t written = 0;
            esp_err_t err = i2s_channel_write(s_i2s_tx, s_stereo_buffer, batch * 2 * sizeof(short),
                              &written, pdMS_TO_TICKS(1000));
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "I2S err at chunk %d: %s", chunk, esp_err_to_name(err));
                goto done;
            }
            offset += batch;
        }
        total += len;
        if (chunk % 200 == 0) {
            ESP_LOGI(TAG, "  progress: %d chunks, %d samples (%.1f sec)",
                     chunk, total, (float)total / s_sample_rate);
        }
        chunk++;
    }
done:
    i2s_write_silence_ms(TTS_TAIL_SILENCE_MS);
    ESP_LOGI(TAG, "Done: %d samples (%.1f sec), %d chunks",
             total, (float)total / s_sample_rate, chunk);
    if (s_tts_mutex) {
        xSemaphoreGive(s_tts_mutex);
    }
}

// ---------------------------------------------------------------
// 硬件测试：1kHz 正弦波，跳过 TTS，直接测 I2S→功放→喇叭
// ---------------------------------------------------------------
void tts_sine_test(void)
{
    if (!s_i2s_tx) { ESP_LOGE(TAG, "I2S not initialized"); return; }

    int sample_rate = 16000;
    int freq = 1000;         // 1kHz 纯音
    int duration = 3;        // 播 3 秒
    int total = sample_rate * duration;

    short *buf = malloc(total * sizeof(short));
    if (!buf) { ESP_LOGE(TAG, "malloc failed"); return; }

    for (int i = 0; i < total; i++) {
        buf[i] = (short)(12000 * sinf(2.0f * M_PI * freq * i / sample_rate));
    }

    ESP_LOGI(TAG, "Sine test: %dHz, %d sec, %d samples", freq, duration, total);
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_i2s_tx, buf, total * sizeof(short),
                      &written, pdMS_TO_TICKS(5000));
    free(buf);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Sine test I2S err: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Sine test done: wrote %u bytes", (unsigned)written);
    }
}
