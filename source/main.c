#include "config.h"

#include "utils/init.h"
#include "utils/logger.h"
#include "utils/overlay.h"
#include "utils/settings.h"
#include "utils/tt_activity.h"
#include "utils/utils.h"

#include "reimpl/keycodes.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <psp2/touch.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#include <falso_jni/FalsoJNI.h>
#include <falso_jni/FalsoJNI_ImplBridge.h>
#include <so_util/so_util.h>
#include <pthread.h>

#define ACTIVITY_CLASS (jclass)0x42424242

// Balanced heap: leaves generous RAM for vitaGL pools + 16 MB FIOS2 RAM cache
int _newlib_heap_size_user = 192 * 1024 * 1024;

#ifdef USE_SCELIBC_IO
int sceLibcHeapSize = 4 * 1024 * 1024;
#endif

TTActivity activity;
so_module so_mod;

extern int g_has_4th_core;
static atomic_bool g_app_paused = ATOMIC_VAR_INIT(false);

typedef struct {
    uint32_t sce_button;
    jint android_button;
} ButtonMapping;

// Fixed system/D-Pad mappings; the 12 action buttons come dynamically from setting_btnMap[]
static const ButtonMapping k_fixed_mapping[] = {
    {SCE_CTRL_UP, AKEYCODE_DPAD_UP},
    {SCE_CTRL_RIGHT, AKEYCODE_DPAD_RIGHT},
    {SCE_CTRL_DOWN, AKEYCODE_DPAD_DOWN},
    {SCE_CTRL_LEFT, AKEYCODE_DPAD_LEFT},
    {SCE_CTRL_PSBUTTON, AKEYCODE_HOME},
};

static const jint k_action_android_codes[SETTING_BTN_MAP_COUNT] = {
    AKEYCODE_BUTTON_A,      // 0: JUMP
    AKEYCODE_BUTTON_B,      // 1: SPECIAL
    AKEYCODE_BUTTON_X,      // 2: ACTION
    AKEYCODE_BUTTON_Y,      // 3: TAG
    AKEYCODE_BUTTON_L1,     // 4: L1
    AKEYCODE_BUTTON_R1,     // 5: R1
    AKEYCODE_BUTTON_L2,     // 6: L2
    AKEYCODE_BUTTON_R2,     // 7: R2
    AKEYCODE_BUTTON_THUMBL, // 8: L3
    AKEYCODE_BUTTON_THUMBR, // 9: R3
    AKEYCODE_BUTTON_START,  // 10: START
    AKEYCODE_BUTTON_SELECT, // 11: SELECT
};

static float *g_engine_gamepad_axis = NULL;
static uint8_t *g_engine_gamepad_connected = NULL;

static void ensure_gamepad_connected(void) {
    void (*set_connected)(JNIEnv *, jclass, jboolean) = (void (*)(JNIEnv *, jclass, jboolean)) so_symbol(
        &so_mod, "Java_com_tt_tech_CheckGamepadStatus_nativeSetGamePadConnected");
    if (set_connected) {
        set_connected(&jni, ACTIVITY_CLASS, 1);
    }
    if (!g_engine_gamepad_connected) {
        g_engine_gamepad_connected = (uint8_t *)so_symbol(&so_mod, "_ZN15NuInputDevicePS18m_gamepadConnectedE");
    }
    if (g_engine_gamepad_connected) {
        *g_engine_gamepad_connected = 1;
    }
    if (!g_engine_gamepad_axis) {
        g_engine_gamepad_axis = (float *)so_symbol(&so_mod, "_ZN15NuInputDevicePS13m_gamePadAxisE");
    }
}

void controls_init(void) {
    // Enable analog sticks and front (+ optional rear) touchscreen
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    if (setting_rearTouch) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
    }

    ensure_gamepad_connected();
}

#define BIT_TO_FLOAT(flags, bit) ((flags & bit) == bit ? 1.0f : 0.0f)

static float apply_deadzone(uint8_t raw, float dz) {
    // Center strictly on 128 so left/up are cleanly negative and right/down positive.
    float v = (float)((int)raw - 128) / 127.0f;
    if (v < -1.0f) v = -1.0f;
    else if (v > 1.0f) v = 1.0f;

    float av = fabsf(v);
    if (av <= dz) {
        return 0.0f;
    }
    float scaled = (av - dz) / (1.0f - dz);
    if (scaled > 1.0f) scaled = 1.0f;
    return (v < 0.0f) ? -scaled : scaled;
}

static float scale_and_clamp_axis(float v, float sens, bool invert) {
    if (invert) v = -v;
    v *= sens;
    if (v < -1.0f) return -1.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static uint32_t sample_rear_touch_buttons(void) {
    if (!setting_rearTouch) {
        return 0;
    }

    SceTouchData back;
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &back, 1) < 0) {
        return 0;
    }

    uint32_t extra = 0;
    for (SceUInt32 i = 0; i < back.reportNum; ++i) {
        // Rear touchpad panel coordinates: x in [0..1919], y in [108..889]
        int right = (back.report[i].x >= 960);
        int bottom = (back.report[i].y >= 544);
        int zone_idx = (bottom ? 2 : 0) + (right ? 1 : 0);
        extra |= (uint32_t)setting_rearZone[zone_idx];
    }
    return extra;
}

void poll_pad(void) {
    static uint32_t old_buttons = 0;
    static bool was_overlay_open = false;
    static SceCtrlData pad;

    sceCtrlPeekBufferPositiveExt2(0, &pad, 1);

    const uint32_t cur_buttons = pad.buttons | sample_rear_touch_buttons();
    const uint32_t pressed_buttons = cur_buttons & ~old_buttons;

    overlay_handle_input(cur_buttons, pressed_buttons);
    const bool ov_open = overlay_is_open();

    if (ov_open) {
        if (!was_overlay_open) {
            // Release all held game buttons & zero sticks when entering overlay
            for (size_t i = 0; i < sizeof(k_fixed_mapping) / sizeof(ButtonMapping); i++) {
                activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, k_fixed_mapping[i].android_button);
            }
            for (int i = 0; i < SETTING_BTN_MAP_COUNT; i++) {
                activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, k_action_android_codes[i]);
            }
            activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, AKEYCODE_BACK);
            activity.nativeUpdateGamepadAxisValues(&jni, ACTIVITY_CLASS, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            if (g_engine_gamepad_axis) {
                g_engine_gamepad_axis[2] = 0.0f;
                g_engine_gamepad_axis[3] = 0.0f;
                g_engine_gamepad_axis[4] = 0.0f;
                g_engine_gamepad_axis[5] = 0.0f;
            }
        }
        was_overlay_open = true;
        old_buttons = cur_buttons;
        return;
    }

    if (was_overlay_open) {
        // Ignore buttons still held down from closing the overlay
        was_overlay_open = false;
        old_buttons = cur_buttons;
        return;
    }

    const uint32_t released_buttons = ~cur_buttons & old_buttons;

    for (size_t i = 0; i < sizeof(k_fixed_mapping) / sizeof(ButtonMapping); i++) {
        uint32_t b = k_fixed_mapping[i].sce_button;
        if ((pressed_buttons & b) == b) {
            activity.nativeOnKeyDown(&jni, ACTIVITY_CLASS, k_fixed_mapping[i].android_button);
        }
        if ((released_buttons & b) == b) {
            activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, k_fixed_mapping[i].android_button);
        }
    }

    for (int i = 0; i < SETTING_BTN_MAP_COUNT; i++) {
        uint32_t b = (uint32_t)setting_btnMap[i];
        if (b == 0) continue;
        if ((pressed_buttons & b) == b) {
            activity.nativeOnKeyDown(&jni, ACTIVITY_CLASS, k_action_android_codes[i]);
            if (i == 11) { // SELECT also emits Android BACK
                activity.nativeOnKeyDown(&jni, ACTIVITY_CLASS, AKEYCODE_BACK);
            }
        }
        if ((released_buttons & b) == b) {
            activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, k_action_android_codes[i]);
            if (i == 11) {
                activity.nativeOnKeyUp(&jni, ACTIVITY_CLASS, AKEYCODE_BACK);
            }
        }
    }

    const float dz = (float)setting_deadzone / 100.0f;
    const float rsens_x = (float)setting_rightStickSensX / 100.0f;
    const float rsens_y = (float)setting_rightStickSensY / 100.0f;
    const float hatX = BIT_TO_FLOAT(cur_buttons, SCE_CTRL_RIGHT) - BIT_TO_FLOAT(cur_buttons, SCE_CTRL_LEFT);
    const float hatY = BIT_TO_FLOAT(cur_buttons, SCE_CTRL_DOWN) - BIT_TO_FLOAT(cur_buttons, SCE_CTRL_UP);
    uint8_t raw_lx = setting_swapSticks ? pad.rx : pad.lx;
    uint8_t raw_ly = setting_swapSticks ? pad.ry : pad.ly;
    uint8_t raw_rx = setting_swapSticks ? pad.lx : pad.rx;
    uint8_t raw_ry = setting_swapSticks ? pad.ly : pad.ry;
    const float lX = apply_deadzone(raw_lx, dz);
    const float lY = apply_deadzone(raw_ly, dz);
    const float rX = scale_and_clamp_axis(apply_deadzone(raw_rx, dz), rsens_x, setting_rightStickInvertX);
    const float rY = scale_and_clamp_axis(apply_deadzone(raw_ry, dz), rsens_y, setting_rightStickInvertY);

    activity.nativeUpdateGamepadAxisValues(&jni, ACTIVITY_CLASS, hatX, hatY, lX, lY, rX, rY);

    // Also feed analog L2/R2 trigger slots (m_gamePadAxis[4..5]) using dynamic btnMap[6..7]
    if (g_engine_gamepad_axis) {
        g_engine_gamepad_axis[2] = rX;
        g_engine_gamepad_axis[3] = rY;
        g_engine_gamepad_axis[4] = BIT_TO_FLOAT(cur_buttons, (uint32_t)setting_btnMap[6]);
        g_engine_gamepad_axis[5] = BIT_TO_FLOAT(cur_buttons, (uint32_t)setting_btnMap[7]);
    }
    if (g_engine_gamepad_connected && *g_engine_gamepad_connected == 0) {
        *g_engine_gamepad_connected = 1;
    }

    old_buttons = cur_buttons;
}

void poll_touch(void) {
    static SceUInt8 ids[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    static SceTouchData old_touch, touch;

    if (!setting_frontTouch) {
        for (size_t j = 0; j < sizeof(ids) / sizeof(SceUInt8); ++j) {
            if (ids[j] != 0xff) {
                activity.nativeOnTouchUp(&jni, ACTIVITY_CLASS, (jint)j, (jint)j);
                ids[j] = 0xff;
            }
        }
        sceClibMemset(&old_touch, 0, sizeof(SceTouchData));
        return;
    }

    const float scale_x = (float)settings_get_width() / 1920.0f;
    const float scale_y = (float)settings_get_height() / 1088.0f;

    sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1);

    for (SceUInt32 i = 0; i < touch.reportNum; ++i) {
        const SceUInt8 id = touch.report[i].id;
        const float x = (float) touch.report[i].x * scale_x;
        const float y = (float) touch.report[i].y * scale_y;

        int is_move = 0;
        for (SceUInt32 j = 0; j < old_touch.reportNum; ++j) {
            if (id == old_touch.report[j].id) {
                is_move = 1;
                break;
            }
        }

        if (is_move == 0) {
            for (size_t j = 0; j < sizeof(ids) / sizeof(SceUInt8); ++j) {
                if (ids[j] == 0xff) {
                    ids[j] = id;
                    activity.nativeOnTouchDown(&jni, ACTIVITY_CLASS, (jint)j, (jint)j, x, y);
                    break;
                }
            }
        } else {
            for (size_t j = 0; j < sizeof(ids) / sizeof(SceUInt8); ++j) {
                if (ids[j] == id) {
                    activity.nativeOnTouchMove(&jni, ACTIVITY_CLASS, (jint)j, (jint)j, x, y);
                    break;
                }
            }
        }
    }

    for (SceUInt32 i = 0; i < old_touch.reportNum; ++i) {
        const SceUInt8 id = old_touch.report[i].id;

        int is_up = 1;
        for (SceUInt32 j = 0; j < touch.reportNum; ++j) {
            if (touch.report[j].id == id) {
                is_up = 0;
                break;
            }
        }

        if (is_up == 1) {
            for (size_t j = 0; j < sizeof(ids) / sizeof(SceUInt8); ++j) {
                if (ids[j] == id) {
                    ids[j] = 0xff;
                    activity.nativeOnTouchUp(&jni, ACTIVITY_CLASS, (jint)j, (jint)j);
                    break;
                }
            }
        }
    }

    sceClibMemcpy(&old_touch, &touch, sizeof(SceTouchData));
}

void *controls_thread(void *arg) {
    (void)arg;
    // Pin to Core 2 (keeps Core 1 free for renderThread_main and Core 3 dedicated to lswtcs_mixer)
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_2);

    while (1) {
        if (!atomic_load_explicit(&g_app_paused, memory_order_acquire)) {
            if (!overlay_is_open()) {
                poll_touch();
            }
            poll_pad();
        }
        sceKernelDelayThread(1000000 / 60);
    }

    return NULL;
}

int power_callback(int notifyId, int notifyCount, int powerInfo, void *userData) {
    (void)notifyId;
    (void)notifyCount;
    (void)userData;

    if ((powerInfo & SCE_POWER_CB_APP_RESUME) == SCE_POWER_CB_APP_RESUME ||
        (powerInfo & SCE_POWER_CB_APP_RESUMING) == SCE_POWER_CB_APP_RESUMING) {
        if (atomic_exchange_explicit(&g_app_paused, false, memory_order_acq_rel)) {
            activity.nativeOnResume(&jni, ACTIVITY_CLASS);
            activity.nativeOnWindowFocusChanged(&jni, ACTIVITY_CLASS, 1);
        }
    } else if ((powerInfo & SCE_POWER_CB_APP_SUSPEND) == SCE_POWER_CB_APP_SUSPEND ||
               (powerInfo & SCE_POWER_CB_SYSTEM_SUSPEND) == SCE_POWER_CB_SYSTEM_SUSPEND) {
        if (!atomic_exchange_explicit(&g_app_paused, true, memory_order_acq_rel)) {
            activity.nativeOnWindowFocusChanged(&jni, ACTIVITY_CLASS, 0);
            activity.nativeOnPause(&jni, ACTIVITY_CLASS);
        }
    }
    return 0;
}

int callback_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    int cbid = sceKernelCreateCallback("powerCallback", 0, power_callback, NULL);
    int registered = scePowerRegisterCallback(cbid);

    for (;;) {
        sceKernelDelayThreadCB(10 * 1000 * 1000);
    }

    return registered;
}

SceUID callback_init(void) {
    SceUID thid = sceKernelCreateThread("callbackThread", callback_thread, 0x10000100, 0x10000, 0, 0, NULL);

    if (thid >= 0) {
        sceKernelStartThread(thid, 0, NULL);
    }

    return thid;
}

void tt_activity_on_create(void) {
    JavaDynArray *paths = jda_alloc(4, FIELD_TYPE_OBJECT);
    ((jobject *) paths->array)[0] = ASSET_PACK_AUDIO_PATH;
    ((jobject *) paths->array)[1] = ASSET_PACK_LEVELS_PATH;
    ((jobject *) paths->array)[2] = ASSET_PACK_OTHERS_PATH;
    ((jobject *) paths->array)[3] = ASSET_PACK_TEXTURES_PATH;

    activity.nativeCacheJNIVars(&jni, ACTIVITY_CLASS);
    activity.nativeSetManufacturer(&jni, ACTIVITY_CLASS, ANDROID_OS_BUILD_MANUFACTURER);
    activity.nativeSetModel(&jni, ACTIVITY_CLASS, ANDROID_OS_BUILD_MODEL);
    activity.nativeSetObbInfo(&jni, ACTIVITY_CLASS, OBB_INFO_MAIN_VERSION, OBB_INFO_MAIN_SIZE, OBB_INFO_PATCH_VERSION,
                              OBB_INFO_PATCH_SIZE, APK_VERSION_NAME, OBB_INFO_FORCE_ETC1);
    activity.nativeAddAssetsPath(&jni, ACTIVITY_CLASS, (jobjectArray)paths);
    activity.nativeSetCaps(&jni, ACTIVITY_CLASS, 0);

    // startGame
    activity.nativeSetPath(&jni, ACTIVITY_CLASS, ACTIVITY_INTERNAL_PATH);
    activity.nativeSetLanguage(&jni, ACTIVITY_CLASS, (jstring) locale_str());
    activity.nativeSetAndroidVersion(&jni, ACTIVITY_CLASS, ANDROID_OS_BUILD_VERSION_RELEASE);
    activity.nativeSetAssetManager(&jni, ACTIVITY_CLASS, (jobject) 0x24242424);
    activity.nativeOnCreate(&jni, ACTIVITY_CLASS);
}

void tt_activity_surface_changed(jobject surface) {
    activity.nativeSetSurface(&jni, ACTIVITY_CLASS, surface);
    activity.nativeSetScreenDimesions(&jni, ACTIVITY_CLASS,
                                      ((float)settings_get_width() / 220.0f) * 25.4f,
                                      ((float)settings_get_height() / 220.0f) * 25.4f);
}

void tt_activity_surface_created(jobject surface) {
    activity.nativeSetSurface(&jni, ACTIVITY_CLASS, surface);
}

int main(void) {
    soloader_init_all();

    ((JNIEXPORT jint(*)(JavaVM *, void *)) so_symbol(&so_mod, "JNI_OnLoad"))(&jvm, NULL);

    controls_init();

    tt_activity_on_create();
    l_info("onCreate passed");
    activity.nativeOnStart(&jni, ACTIVITY_CLASS);
    l_info("onStart passed");
    activity.nativeOnResume(&jni, ACTIVITY_CLASS);
    l_info("onResume passed");

    // Re-assert hardware gamepad connection after nativeOnCreate/OnResume
    ensure_gamepad_connected();

    callback_init();

    tt_activity_surface_created((jobject) 0x24242424);
    l_info("surfaceCreated passed");
    tt_activity_surface_changed((jobject) 0x24242424);
    l_info("surfaceChanged passed");
    activity.nativeOnWindowFocusChanged(&jni, ACTIVITY_CLASS, 1);
    l_info("onWindowFocusChanged passed");

    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_create(&t, &attr, &controls_thread, NULL);
    pthread_detach(t);
    pthread_attr_destroy(&attr);

    return sceKernelExitDeleteThread(0);
}
