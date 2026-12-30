/* tw — see LICENSE file for copyright and license details. */

static const char *remote = "transmission-remote"; /* env TW_TR overrides (tests) */
static const int refresh = 1500;               /* ms between list reloads */
static const char *clipcmd[] = { "xclip", "-o", "-selection", "clipboard", NULL };
static const char *startcmd[] = { "torrent", "start", NULL };
static const char *stopcmd[] = { "torrent", "stop", NULL };
static const char *notifycmd[] = { "notify-send", "-i", "emblem-downloads", "torrent", NULL };
