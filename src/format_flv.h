/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* format_flv.h
 *
 * FLV source format (video/x-flv): what the RTMP ingest (rtmp.c) produces, or any
 * source client that PUTs an FLV stream. Keeps the FLV header + onMetaData + the
 * H.264 / AAC sequence headers for listeners that join later, and starts every new
 * listener on a video keyframe.
 *
 * 2026-12-09  Initial version (RTMP ingest for DJ Pulse / The TV Decks).
 */
#ifndef __FORMAT_FLV_H__
#define __FORMAT_FLV_H__

#include "format.h"

int format_flv_get_plugin (format_plugin_t *plugin);

#endif  /* __FORMAT_FLV_H__ */
