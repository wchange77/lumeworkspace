/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Headless E2E box/audio process: links real box/audio/ 48 kHz stereo mixer,
 * Contract 3 audio.route JSON parser, Contract 5 LumeAudioFrame &
 * LumeTileLatencyReport A/V sync controller, drift-compensating micro-resampler,
 * and LUME_AUDIO_BACKEND_NULL pull backend.
 */

#define _POSIX_C_SOURCE 200809L

#include "lume_audio_backend.h"
#include "lume_audio_bus.h"

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static LumeAudioBus* g_bus = NULL;
static LumeAudioBackend* g_backend = NULL;
static float g_prev_l = 0.0f;
static bool g_have_prev = false;
static uint64_t g_route_sample_cursor = 0u;

static void fill_sine_f32(float* buf, size_t frames, double freq_hz, double amp, uint64_t start) {
    for (size_t i = 0; i < frames; ++i) {
        double phase = 2.0 * M_PI * freq_hz * (double)(start + i) / (double)LUME_AUDIO_SAMPLE_RATE;
        float s = (float)(amp * sin(phase));
        buf[i * 2u] = s;
        buf[i * 2u + 1u] = s;
    }
}

static void cmd_attach(const char* args) {
    uint32_t tile_id = 0;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad ATTACH\"}\n");
        return;
    }
    int rc = lume_audio_bus_attach_tile(g_bus, tile_id);
    printf("{\"ok\":%s,\"rc\":%d}\n", rc == LUME_AUDIO_OK ? "true" : "false", rc);
}

static void cmd_focus(const char* args) {
    uint32_t tile_id = 0;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad FOCUS\"}\n");
        return;
    }
    int rc = lume_audio_bus_set_focused_tile(g_bus, tile_id);
    printf("{\"ok\":%s,\"rc\":%d}\n", rc == LUME_AUDIO_OK ? "true" : "false", rc);
}

static void cmd_route_json(const char* json) {
    LumeAudioRoute route;
    memset(&route, 0, sizeof route);
    int prc = lume_audio_route_parse_json(json, strlen(json), &route);
    if (prc != LUME_AUDIO_OK) {
        printf("{\"ok\":false,\"error\":\"route_parse\",\"rc\":%d}\n", prc);
        return;
    }
    int src = lume_audio_bus_set_route(g_bus, route.mode, route.tile_id);
    printf("{\"ok\":%s,\"rc\":%d,\"mode\":\"%s\",\"tile_id\":%" PRIu32 "}\n",
           src == LUME_AUDIO_OK ? "true" : "false", src,
           lume_audio_route_mode_to_str(route.mode), route.tile_id);
}

static void cmd_report_latency(const char* args) {
    LumeTileLatencyReport rep;
    memset(&rep, 0, sizeof rep);
    if (sscanf(args, "%" SCNu32 " %" SCNu32 " %" SCNu32 " %" SCNu32,
               &rep.tile_id, &rep.decode_ready_us, &rep.sensor_to_scanout_us,
               &rep.tile_latency_us) != 4) {
        printf("{\"ok\":false,\"error\":\"bad REPORT_LATENCY\"}\n");
        return;
    }
    int rc = lume_audio_bus_report_tile_latency(g_bus, &rep);
    uint32_t stored = 0;
    (void)lume_audio_bus_get_tile_latency_us(g_bus, rep.tile_id, &stored);
    printf("{\"ok\":%s,\"rc\":%d,\"tile_id\":%" PRIu32 ",\"stored_latency_us\":%" PRIu32 "}\n",
           rc == LUME_AUDIO_OK ? "true" : "false", rc, rep.tile_id, stored);
}

static void cmd_run_route_blocks(const char* args) {
    uint32_t t1 = 0, t2 = 0, t3 = 0, blocks = 0;
    if (sscanf(args, "%" SCNu32 " %" SCNu32 " %" SCNu32 " %" SCNu32, &t1, &t2, &t3, &blocks) != 4 ||
        blocks == 0u || blocks > 200u) {
        printf("{\"ok\":false,\"error\":\"bad RUN_ROUTE_BLOCKS\"}\n");
        return;
    }

    const size_t block = 240u;
    float in1[240 * 2], in2[240 * 2], in3[240 * 2], out[240 * 2];
    uint64_t nan_inf = 0u, clipped = 0u;
    float max_abs = 0.0f, max_delta = 0.0f;

    for (uint32_t b = 0; b < blocks; ++b) {
        fill_sine_f32(in1, block, 440.0, 0.35, g_route_sample_cursor);
        fill_sine_f32(in2, block, 660.0, 0.35, g_route_sample_cursor);
        fill_sine_f32(in3, block, 880.0, 0.35, g_route_sample_cursor);

        const uint32_t tids[3] = {t1, t2, t3};
        const float* bufs[3] = {in1, in2, in3};
        for (int k = 0; k < 3; ++k) {
            if (tids[k] == 0u) {
                continue;
            }
            LumeAudioFrame f;
            memset(&f, 0, sizeof f);
            f.tile_id = tids[k];
            f.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
            f.channels = LUME_AUDIO_CHANNELS;
            f.codec = LUME_AUDIO_CODEC_PCM_F32;
            f.pts_us = 0u;
            f.data = bufs[k];
            f.data_bytes = block * LUME_AUDIO_CHANNELS * sizeof(float);
            f.frames = (uint32_t)block;
            size_t written = 0;
            if (lume_audio_bus_push_contract_frame(g_bus, &f, &written) != LUME_AUDIO_OK) {
                printf("{\"ok\":false,\"error\":\"push_contract_frame failed\"}\n");
                return;
            }
        }
        g_route_sample_cursor += block;

        int rrc = lume_audio_backend_null_render_f32(g_backend, out, block);
        if (rrc != LUME_AUDIO_OK) {
            printf("{\"ok\":false,\"error\":\"null_render_f32 failed\",\"rc\":%d}\n", rrc);
            return;
        }
        for (size_t i = 0; i < block; ++i) {
            float l = out[i * 2u];
            float r = out[i * 2u + 1u];
            if (!isfinite(l) || !isfinite(r)) {
                nan_inf++;
                continue;
            }
            float al = fabsf(l);
            float ar = fabsf(r);
            if (al > 1.0f || ar > 1.0f) {
                clipped++;
            }
            if (al > max_abs) {
                max_abs = al;
            }
            if (ar > max_abs) {
                max_abs = ar;
            }
            if (g_have_prev) {
                float d = fabsf(l - g_prev_l);
                if (d > max_delta) {
                    max_delta = d;
                }
            }
            g_prev_l = l;
            g_have_prev = true;
        }
    }

    LumeAudioTileStats s1, s2, s3;
    memset(&s1, 0, sizeof s1);
    memset(&s2, 0, sizeof s2);
    memset(&s3, 0, sizeof s3);
    if (t1 > 0u) {
        (void)lume_audio_bus_get_tile_stats(g_bus, t1, &s1);
    }
    if (t2 > 0u) {
        (void)lume_audio_bus_get_tile_stats(g_bus, t2, &s2);
    }
    if (t3 > 0u) {
        (void)lume_audio_bus_get_tile_stats(g_bus, t3, &s3);
    }
    LumeAudioBackendStats bst;
    lume_audio_backend_get_stats(g_backend, &bst);
    printf("{\"ok\":true,\"nan_inf\":%" PRIu64 ",\"clipped\":%" PRIu64
           ",\"max_abs\":%.6f,\"max_delta\":%.6f"
           ",\"gain_t1\":%.4f,\"gain_t2\":%.4f,\"gain_t3\":%.4f"
           ",\"callbacks_total\":%" PRIu64 ",\"frames_rendered\":%" PRIu64 "}\n",
           nan_inf, clipped, (double)max_abs, (double)max_delta,
           (double)s1.current_gain, (double)s2.current_gain, (double)s3.current_gain,
           bst.callbacks_total, bst.frames_rendered);
}

static void cmd_run_avsync(const char* args) {
    uint32_t tile_id = 0, blocks = 0;
    int32_t drift_ppm = 0;
    if (sscanf(args, "%" SCNu32 " %" SCNd32 " %" SCNu32, &tile_id, &drift_ppm, &blocks) != 3 ||
        tile_id == 0u || blocks < 200u || blocks > 4000u) {
        printf("{\"ok\":false,\"error\":\"bad RUN_AVSYNC\"}\n");
        return;
    }

    /* Detach & reattach tile cleanly so ring/anchor starts fresh for timed Contract 5 frames,
     * while preserving the reported tile_latency_us! */
    uint32_t latency_us = 0u;
    if (lume_audio_bus_get_tile_latency_us(g_bus, tile_id, &latency_us) != LUME_AUDIO_OK) {
        printf("{\"ok\":false,\"error\":\"tile not attached\"}\n");
        return;
    }
    (void)lume_audio_bus_detach_tile(g_bus, tile_id);
    if (lume_audio_bus_attach_tile(g_bus, tile_id) != LUME_AUDIO_OK) {
        printf("{\"ok\":false,\"error\":\"reattach failed\"}\n");
        return;
    }
    if (lume_audio_bus_set_tile_latency_us(g_bus, tile_id, latency_us) != LUME_AUDIO_OK) {
        printf("{\"ok\":false,\"error\":\"restore latency failed\"}\n");
        return;
    }
    (void)lume_audio_bus_set_route(g_bus, LUME_AUDIO_ROUTE_LOCK, tile_id);

    const uint64_t base_us = 10000000ull;
    const size_t block = 240u;
    const double prod_rate_hz = (double)LUME_AUDIO_SAMPLE_RATE * (1.0 + (double)drift_ppm * 1e-6);
    float in_buf[240 * 2], out_buf[240 * 2];
    uint64_t prod_frames = 0u;

    /* Pre-roll 16 blocks (~80 ms) of timed Contract 5 LumeAudioFrame packets. */
    const double preroll_us = (16.0 * (double)block * 1000000.0) / prod_rate_hz;
    for (int i = 0; i < 16; ++i) {
        fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrame f;
        memset(&f, 0, sizeof f);
        f.tile_id = tile_id;
        f.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
        f.channels = LUME_AUDIO_CHANNELS;
        f.codec = LUME_AUDIO_CODEC_PCM_F32;
        f.pts_us = base_us + (uint64_t)llround(((double)prod_frames * 1000000.0) / prod_rate_hz);
        f.data = in_buf;
        f.data_bytes = block * LUME_AUDIO_CHANNELS * sizeof(float);
        f.frames = (uint32_t)block;
        size_t w = 0u;
        if (lume_audio_bus_push_contract_frame(g_bus, &f, &w) != LUME_AUDIO_OK || w != block) {
            printf("{\"ok\":false,\"error\":\"avsync preroll push failed\"}\n");
            return;
        }
        prod_frames += block;
    }

    uint64_t nan_inf = 0u, clipped = 0u;
    int32_t peak_abs_ppm = 0;
    bool ppm_in_bounds = true;
    bool resampler_active = false;
    float prev_l = 0.0f;
    float max_delta = 0.0f;

    for (uint64_t b = 0u; b < (uint64_t)blocks; ++b) {
        double wall_elapsed_us =
            ((double)b * (double)block * 1000000.0) / (double)LUME_AUDIO_SAMPLE_RATE;
        uint64_t out_ts_us = base_us + (uint64_t)llround(wall_elapsed_us);

        while ((((double)(prod_frames + block) * 1000000.0) / prod_rate_hz) <=
               wall_elapsed_us + preroll_us) {
            fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
            LumeAudioFrame f;
            memset(&f, 0, sizeof f);
            f.tile_id = tile_id;
            f.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
            f.channels = LUME_AUDIO_CHANNELS;
            f.codec = LUME_AUDIO_CODEC_PCM_F32;
            f.pts_us = base_us + (uint64_t)llround(((double)prod_frames * 1000000.0) / prod_rate_hz);
            f.data = in_buf;
            f.data_bytes = block * LUME_AUDIO_CHANNELS * sizeof(float);
            f.frames = (uint32_t)block;
            size_t w = 0u;
            if (lume_audio_bus_push_contract_frame(g_bus, &f, &w) != LUME_AUDIO_OK) {
                printf("{\"ok\":false,\"error\":\"avsync steady push failed\"}\n");
                return;
            }
            prod_frames += block;
        }

        size_t got = lume_audio_bus_render_at_f32(g_bus, out_buf, block, out_ts_us);
        if (got != block) {
            printf("{\"ok\":false,\"error\":\"render_at_f32 short read\"}\n");
            return;
        }
        for (size_t i = 0; i < block; ++i) {
            float l = out_buf[i * 2u];
            float r = out_buf[i * 2u + 1u];
            if (!isfinite(l) || !isfinite(r)) {
                nan_inf++;
                continue;
            }
            if (fabsf(l) > 1.0f || fabsf(r) > 1.0f) {
                clipped++;
            }
            if (b > 0u || i > 0u) {
                float d = fabsf(l - prev_l);
                if (d > max_delta) {
                    max_delta = d;
                }
            }
            prev_l = l;
        }

        LumeAudioTileStats ts;
        if (lume_audio_bus_get_tile_stats(g_bus, tile_id, &ts) == LUME_AUDIO_OK) {
            int32_t ap = ts.resample_ppm < 0 ? -ts.resample_ppm : ts.resample_ppm;
            if (ap > peak_abs_ppm) {
                peak_abs_ppm = ap;
            }
            if (ap > 0) {
                resampler_active = true;
            }
            if (ap > (int32_t)LUME_AUDIO_SYNC_MAX_PPM) {
                ppm_in_bounds = false;
            }
        }
    }

    LumeAudioTileStats final_ts;
    memset(&final_ts, 0, sizeof final_ts);
    (void)lume_audio_bus_get_tile_stats(g_bus, tile_id, &final_ts);
    printf("{\"ok\":true,\"tile_id\":%" PRIu32 ",\"latency_us\":%" PRIu32
           ",\"last_skew_us\":%" PRId64 ",\"resample_ppm\":%" PRId32
           ",\"peak_abs_ppm\":%" PRId32 ",\"resampler_active\":%s"
           ",\"ppm_in_bounds\":%s,\"resync_count\":%" PRIu64
           ",\"nan_inf\":%" PRIu64 ",\"clipped\":%" PRIu64 ",\"max_delta\":%.6f}\n",
           tile_id, final_ts.latency_us, final_ts.last_skew_us, final_ts.resample_ppm,
           peak_abs_ppm, resampler_active ? "true" : "false",
           ppm_in_bounds ? "true" : "false", final_ts.resync_count,
           nan_inf, clipped, (double)max_delta);
}

static void cmd_stats(void) {
    LumeAudioBusStats bs;
    LumeAudioBackendStats ks;
    LumeAudioBackendInfo bi;
    lume_audio_bus_get_stats(g_bus, &bs);
    lume_audio_backend_get_stats(g_backend, &ks);
    lume_audio_backend_get_info(g_backend, &bi);
    printf("{\"ok\":true,\"backend\":\"%s\",\"sample_rate\":%" PRIu32
           ",\"channels\":%" PRIu32 ",\"route_mode\":\"%s\",\"route_tile_id\":%" PRIu32
           ",\"rendered_frames\":%" PRIu64 ",\"callbacks_total\":%" PRIu64
           ",\"backend_frames\":%" PRIu64 ",\"sanitized_samples\":%" PRIu64 "}\n",
           bi.name, bi.sample_rate, bi.channels,
           lume_audio_route_mode_to_str(bs.route.mode), bs.route.tile_id,
           bs.rendered_frames, ks.callbacks_total, ks.frames_rendered,
           bs.sanitized_samples);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    LumeAudioBusConfig bcfg;
    lume_audio_bus_config_init(&bcfg);
    bcfg.ring_capacity_frames = 16384u;
    if (lume_audio_bus_create(&bcfg, &g_bus) != LUME_AUDIO_OK) {
        fprintf(stderr, "lume-e2e-box-audio: bus create failed\n");
        return 1;
    }

    LumeAudioBackendConfig kcfg;
    lume_audio_backend_config_init(&kcfg);
    kcfg.preferred_kind = LUME_AUDIO_BACKEND_NULL;
    if (lume_audio_backend_create(g_bus, &kcfg, &g_backend) != LUME_AUDIO_OK ||
        lume_audio_backend_start(g_backend) != LUME_AUDIO_OK) {
        fprintf(stderr, "lume-e2e-box-audio: null backend start failed\n");
        lume_audio_backend_destroy(g_backend);
        lume_audio_bus_destroy(g_bus);
        return 1;
    }

    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[1024];
    while (fgets(line, sizeof line, stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        if (strncmp(line, "ATTACH ", 7) == 0) {
            cmd_attach(line + 7);
        } else if (strncmp(line, "FOCUS ", 6) == 0) {
            cmd_focus(line + 6);
        } else if (strncmp(line, "ROUTE_JSON ", 11) == 0) {
            cmd_route_json(line + 11);
        } else if (strncmp(line, "REPORT_LATENCY ", 15) == 0) {
            cmd_report_latency(line + 15);
        } else if (strncmp(line, "RUN_ROUTE_BLOCKS ", 17) == 0) {
            cmd_run_route_blocks(line + 17);
        } else if (strncmp(line, "RUN_AVSYNC ", 11) == 0) {
            cmd_run_avsync(line + 11);
        } else if (strcmp(line, "STATS") == 0) {
            cmd_stats();
        } else if (strcmp(line, "QUIT") == 0) {
            break;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    (void)lume_audio_backend_stop(g_backend);
    lume_audio_backend_destroy(g_backend);
    lume_audio_bus_destroy(g_bus);
    printf("{\"ok\":true,\"quit\":true}\n");
    return 0;
}
