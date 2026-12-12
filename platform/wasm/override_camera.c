/* RhGeom_CreateCameraMatrix2 (listed in platform/overrides.txt): the decomp's own body, given a
 * camera direction that is never exactly vertical.
 *
 * The function's right axis is (dir.z, 0, -dir.x) normalised. A camera looking straight down
 * (the duel's overhead view: dir (0, -1, 0)) makes it 0 / 0. The EE FPU answers that with its
 * largest finite value and the frame comes out skewed but finite; IEEE floats answer NaN, the
 * game reads the camera back from its matrices, and the whole duel's 3D stayed NaN (every model
 * triangle dropped) from then on. A vertical direction is tilted by 1e-6 toward the heading the
 * camera last had, which is the limit of the camera as it comes to vertical. */
#include "platform.h"

#include <math.h>

#define RhGeom_CreateCameraMatrix2 RhGeom_CreateCameraMatrix2_decomp
#include "src/ee/view_state/func_0020d5e0.c"
#undef RhGeom_CreateCameraMatrix2

void RhGeom_CreateCameraMatrix2(struct DotrViewMatrix *out, float *pos, float *dir, int roll)
{
    static float hx = 0.0f, hz = 1.0f; /* the last heading (horizontal part of dir), unit */
    float h = sqrtf(dir[0] * dir[0] + dir[2] * dir[2]);
    if (h > 1e-4f) {
        hx = dir[0] / h;
        hz = dir[2] / h;
    }
    if (dir[0] * dir[0] + dir[2] * dir[2] > 0.0f) {
        RhGeom_CreateCameraMatrix2_decomp(out, pos, dir, roll);
        return;
    }
    float d[4] __attribute__((aligned(16))) = {dir[0] + 1e-6f * hx, dir[1], dir[2] + 1e-6f * hz, dir[3]};
    RhGeom_CreateCameraMatrix2_decomp(out, pos, d, roll);
}
