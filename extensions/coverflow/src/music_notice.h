#ifndef CF_MUSIC_NOTICE_H
#define CF_MUSIC_NOTICE_H

#include <stdint.h>
#include <stddef.h>

enum cf_music_source { CF_MUSIC_OTHER, CF_MUSIC_MAIN, CF_MUSIC_ALBUMS, CF_MUSIC_SONGS, CF_MUSIC_NOW_PLAYING };

enum cf_music_source cf_music_source_for_top(const void *origin);
enum cf_posture { CF_UNKNOWN_POSTURE = 0, CF_PORTRAIT = 2, CF_LANDSCAPE = 3 };
/* Copy the posture while Music still owns this bounded message prefix.
 * After stock dispatch, pass the saved value with CF_ORIENTATION_NOTICE. */
enum cf_posture cf_music_read_posture(const void *message, size_t bytes);

#endif
