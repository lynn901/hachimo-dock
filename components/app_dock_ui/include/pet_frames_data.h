// SPDX-License-Identifier: Apache-2.0
// Auto-generated from original ai-maker-lab/HachimoDock terrier-clips assets.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PET_CLIP_COUNT 10u
#define PET_FRAMES_PER_CLIP 18u

enum {
    PET_CLIP_IDLE = 0,
    PET_CLIP_THINKING = 1,
    PET_CLIP_WORKING = 2,
    PET_CLIP_WAITING = 3,
    PET_CLIP_DONE = 4,
    PET_CLIP_ERROR = 5,
    PET_CLIP_SLEEP = 6,
    PET_CLIP_LICK = 7,
    PET_CLIP_WELCOME = 8,
    PET_CLIP_LEAVE = 9,
};

typedef struct {
    const uint8_t *data;
    uint32_t size;
} pet_frame_t;

const pet_frame_t *pet_frames_get(uint8_t clip_id, uint8_t frame_idx);

#ifdef __cplusplus
}
#endif