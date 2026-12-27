#include "reimpl/native_window.h"
#include "utils/settings.h"

int32_t ANativeWindow_getHeight(ANativeWindow *window) {
    return settings_get_height();
}

int32_t ANativeWindow_getWidth(ANativeWindow *window) {
    return settings_get_width();
}

int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width,
                                         int32_t height, int32_t format) {
    return 0;
}
