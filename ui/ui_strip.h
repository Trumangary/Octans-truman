#ifndef OCTANS_UI_STRIP_H
#define OCTANS_UI_STRIP_H

#include "ui_internal.h"

namespace octans_ui {

/* Taskbar text strip: renders "device name + battery + charge state" as a translucent
 * pill docked immediately left of the Windows notification area. */

bool StripInit(HWND host_hwnd);
void StripShutdown();

/* Rebuild the displayed content from the latest device snapshot (call whenever tray syncs). */
void StripSync(
    const octans_device_view_t *devices,
    size_t count,
    const char (*pinned_ids)[64],
    size_t pinned_count,
    bool enabled
);

/* Periodic re-anchor / visibility guard (taskbar move, auto-hide, fullscreen app). */
void StripTick();

/* Refresh palette after a light/dark theme change. */
void StripOnThemeChanged(bool is_dark);

/* Re-attach after Explorer restart ("TaskbarCreated"). */
void StripHandleTaskbarCreated();

bool StripIsVisible();

} /* namespace octans_ui */

#endif /* OCTANS_UI_STRIP_H */
