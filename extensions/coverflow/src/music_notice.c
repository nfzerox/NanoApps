#include "music_notice.h"

/* Class identities on 39A10023. Only inspect the live controller returned
 * by Silver, after matching it to the source of the notification. */
enum cf_music_source cf_music_source_for_top(const void *origin)
{
    if (!origin) return CF_MUSIC_OTHER;
    switch (*(const uint32_t *)origin) {
    case 0x087ced24u: return CF_MUSIC_MAIN;
    case 0x087c9be8u: return CF_MUSIC_ALBUMS;
    case 0x087c8fe4u: return CF_MUSIC_SONGS;
    case 0x087d2c58u: return CF_MUSIC_NOW_PLAYING;
    default: return CF_MUSIC_OTHER;
    }
}

enum cf_posture cf_music_read_posture(const void *message, size_t bytes)
{
    /* 39A10023 TOrientationMsg header, then a single-byte posture.
     * Only compare bytes: input may be unaligned and end at the scalar. */
    const uint8_t *p = message;
    static const uint8_t header[] = {0x54, 0x17, 0x7a, 0x08, 0x1c, 0, 0, 0};
    if (!p || bytes <= sizeof(header)) return CF_UNKNOWN_POSTURE;
    for (size_t i = 0; i < sizeof(header); ++i)
        if (p[i] != header[i]) return CF_UNKNOWN_POSTURE;
    uint8_t posture = p[sizeof(header)];
    if (posture == CF_LANDSCAPE || posture == CF_PORTRAIT) return (enum cf_posture)posture;
    return CF_UNKNOWN_POSTURE;
}
