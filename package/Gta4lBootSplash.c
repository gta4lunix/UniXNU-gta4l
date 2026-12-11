// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdbool.h>
#include <stdint.h>

#if __has_include("Gta4lBootLogoData.h")
#include "Gta4lBootLogoData.h"

_Static_assert(GTA4L_LOGO_WIDTH > 0 && GTA4L_LOGO_HEIGHT > 0 &&
    (uint64_t)GTA4L_LOGO_WIDTH * (uint64_t)GTA4L_LOGO_HEIGHT ==
    sizeof(mGta4lLogoAlpha),
    "Gta4lBootLogoData.h mask size mismatch");

static uint32_t
color(uint8_t a)
{
    uint32_t r = GTA4L_LOGO_RED + ((255 - GTA4L_LOGO_RED) * a + 127) / 255;
    uint32_t g = GTA4L_LOGO_GREEN + ((255 - GTA4L_LOGO_GREEN) * a + 127) / 255;
    uint32_t b = GTA4L_LOGO_BLUE + ((255 - GTA4L_LOGO_BLUE) * a + 127) / 255;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}
#endif

bool
gta4l_boot_splash_draw(uintptr_t base, unsigned width, unsigned height,
    unsigned rowbytes, unsigned depth)
{
#if __has_include("Gta4lBootLogoData.h")
    if (!base || (base & 3) || depth != 32 || (rowbytes & 3) ||
        width < GTA4L_LOGO_WIDTH || height < GTA4L_LOGO_HEIGHT ||
        width > 4096 || height > 4096 || rowbytes < 4 * width ||
        rowbytes > 4 * 4096) {
        return false;
    }
    unsigned left = (width - GTA4L_LOGO_WIDTH) / 2;
    unsigned top = (height - GTA4L_LOGO_HEIGHT) / 2;
    uint32_t background = color(0);
    for (unsigned y = 0; y < height; y++) {
        volatile uint32_t *row = (volatile uint32_t *)(base + (uintptr_t)y * rowbytes);
        for (unsigned x = 0; x < width; x++) {
            row[x] = background;
        }
        if (y >= top && y - top < GTA4L_LOGO_HEIGHT) {
            const uint8_t *alpha = mGta4lLogoAlpha + (y - top) * GTA4L_LOGO_WIDTH;
            for (unsigned x = 0; x < GTA4L_LOGO_WIDTH; x++) {
                row[left + x] = color(alpha[x]);
            }
        }
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb oshst" ::: "memory");
#endif
    return true;
#else
    (void)base;
    (void)width;
    (void)height;
    (void)rowbytes;
    (void)depth;
    return false;
#endif
}
