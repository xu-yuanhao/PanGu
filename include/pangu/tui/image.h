#ifndef PANGU_TUI_IMAGE_H
#define PANGU_TUI_IMAGE_H
#include <stddef.h>
#include <pangu/core/core.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Presentation-only image probe: decodes a base64 image payload just far
 * enough to read its pixel dimensions for the placeholder line. Returns 1
 * when width/height were recovered; format is a borrowed static string. */
int pg_tui_image_info(pangu_slice base64, pangu_slice mime_type,
                      unsigned *width, unsigned *height,
                      const char **format);
#ifdef __cplusplus
}
#endif
#endif
