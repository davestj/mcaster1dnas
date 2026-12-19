/* Mcaster1DNAS
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 */

/* rtmp.h
 *
 * RTMP ingest: publish rtmp://host:<rtmp port>/<app>/<mount>?pass=<source password>
 * and the stream goes on air on /<mount> as FLV (video/x-flv).
 *
 * 2026-12-09  Initial version.
 */
#ifndef __RTMP_H__
#define __RTMP_H__

void rtmp_initialize (void);
void rtmp_shutdown (void);

#endif  /* __RTMP_H__ */
