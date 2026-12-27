/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021-2022 Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 * Copyright (C) 2024      Jan Smialkowski
 * Copyright (C) 2026      lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/init.h"

#include "utils/dialog.h"
#include "utils/glutil.h"
#include "utils/logger.h"
#include "utils/settings.h"
#include "utils/tt_activity.h"
#include "utils/utils.h"
#include "reimpl/pthr.h"

#include <string.h>

#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>
#include <fios/fios.h>
#include <malloc.h>

// Base address for the Android .so to be loaded at
#define LOAD_ADDRESS 0x98000000

extern so_module so_mod;

int g_has_4th_core = 0;

static void detect_4th_core(void) {
    SceUID self = sceKernelGetThreadId();
    SceInt32 old_mask = sceKernelGetThreadCpuAffinityMask(self);
    if (sceKernelChangeThreadCpuAffinityMask(self, SCE_KERNEL_CPU_MASK_SYSTEM) >= 0) {
        g_has_4th_core = 1;
        if (old_mask >= 0) {
            sceKernelChangeThreadCpuAffinityMask(self, old_mask);
        }
        l_success("4th CPU core (CapUnlocker) detected!");
    } else {
        g_has_4th_core = 0;
        l_info("4th CPU core not available (3 user cores active).");
    }
}

void soloader_init_all(void) {
    // Initialize thread-safe logger and pthread init mutex before spawning any threads
    logger_init();
    pthr_init();

    // Set configured CPU clock + maximum official bus/GPU/XBAR clocks
    sceAppUtilInit(&(SceAppUtilInitParam){}, &(SceAppUtilBootParam){});
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    detect_4th_core();

    // Load settings early so fast-boot cache, clocks & graphics options are ready
    settings_load();
    // Set 444 MHz ONCE at startup so external plugins (e.g. PSVshell) can override freely
    scePowerSetArmClockFrequency(444);
    l_success("Settings loaded (default CPU 444 MHz; in-game overlay enabled).");

#ifdef USE_SCELIBC_IO
    if (fios_init(DATA_PATH) == 0)
        l_success("FIOS2 initialized (16 MB RAM cache).");
#endif

    if (!module_loaded("kubridge")) {
        l_fatal("kubridge is not loaded.");
        fatal_error("You need to install kubridge.skprx to play this game. "
                    "You can download it at https://github.com/bythos14/kubridge/releases");
    }

    // Check for known outdated kubridge hashes when installed in standard tai folders
    // (Do not abort if loaded from a custom path like uma0:/tai/)
    char *kubridge_hash = NULL;
    if (file_exists("ux0:/tai/kubridge.skprx")) {
        kubridge_hash = file_sha1sum("ux0:/tai/kubridge.skprx");
    } else if (file_exists("ur0:/tai/kubridge.skprx")) {
        kubridge_hash = file_sha1sum("ur0:/tai/kubridge.skprx");
    }

    if (kubridge_hash) {
        l_info("kubridge hash: %s", kubridge_hash);

        const char *currently_installed_version = NULL;
        if (strcmp(kubridge_hash, "E033D76A90C9B8F2D496735C2692AFD8C3ED32FE") == 0) {
            currently_installed_version = "v0.1";
        } else if (strcmp(kubridge_hash, "6CFC985904F9BBE3A4F54DD96197F5DF3E523DCB") == 0) {
            currently_installed_version = "v0.2";
        } else if (strcmp(kubridge_hash, "AFAC6077618245D87CFF9ED2819223E6BB2DE5F8") == 0) {
            currently_installed_version = "v0.3";
        }

        free(kubridge_hash);

        if (currently_installed_version) {
            l_fatal("kubridge check failed.");
            fatal_error("You need to update kubridge.skprx to version v0.3.1 or higher to play this game. "
                        "Currently installed version: %s. "
                        "You can download the update at https://github.com/bythos14/kubridge/releases",
                        currently_installed_version);
        }
    }

    l_success("kubridge check passed.");

    // Fast-boot SO verification: only compute full SHA-1 on first launch or if file size changed
    if (!file_exists(SO_PATH)) {
        l_fatal("SO could not be located.");
        fatal_error("Looks like you haven't installed the data files for this "
                    "port, or they are in an incorrect location. Please make "
                    "sure that you have %s file exactly at that path.", SO_PATH);
    }

    size_t so_sz = file_size(SO_PATH);
    if (so_sz == (size_t)-1 || so_sz == 0) {
        fatal_error("Error: could not read %s.", SO_PATH);
    }

    if (setting_soVerifiedSize != (uint32_t)so_sz) {
        // Load once into RAM, verify SHA-1, and load directly from memory (avoids double SD read!)
        uint8_t *so_buf = NULL;
        size_t loaded_sz = 0;
        if (!file_load(SO_PATH, &so_buf, &loaded_sz) || !so_buf) {
            fatal_error("Error: could not load %s.", SO_PATH);
        }

        char *so_hash = str_sha1sum((const char *)so_buf, loaded_sz);
        l_info("SO hash: %s", so_hash ? so_hash : "(null)");

        bool valid = (so_hash && strcmp(so_hash, "291321330A3789414CAB7D411DAE64DEBC990AD6") == 0);
        free(so_hash);

        if (!valid) {
            free(so_buf);
            l_fatal("SO check failed.");
            fatal_error("Looks like the data files you installed for this port "
                        "are from an unsupported version (v2.0.2.02 / 20202 required). "
                        "Please refer to the README for the list of supported versions.");
        }

        setting_soVerifiedSize = (uint32_t)loaded_sz;
        settings_save();
        l_success("SO check passed (cached for faster future launches).");

        int load_res = so_mem_load(&so_mod, so_buf, loaded_sz, LOAD_ADDRESS);
        free(so_buf);
        if (load_res < 0) {
            l_fatal("SO could not be loaded.");
            fatal_error("Error: could not load %s (0x%x).", SO_PATH, load_res);
        }
    } else {
        l_info("SO size matches verified cache (%zu bytes), skipping SHA-1.", so_sz);
        if (so_file_load(&so_mod, SO_PATH, LOAD_ADDRESS) < 0) {
            l_fatal("SO could not be loaded.");
            fatal_error("Error: could not load %s.", SO_PATH);
        }
    }

    so_relocate(&so_mod);
    l_success("SO relocated.");

    resolve_imports(&so_mod);
    l_success("SO imports resolved.");

    so_patch();
    l_success("SO patched.");

    so_flush_caches(&so_mod);
    l_success("SO caches flushed.");

    so_initialize(&so_mod);
    l_success("SO initialized.");

    so_apply_graphics_settings();

    tt_activity_init();
    l_success("TTActivity initialized.");

    gl_preload();
    l_success("OpenGL preloaded.");

    extern void tex_cache_init(void);
    tex_cache_init();

    jni_init();
    l_success("FalsoJNI initialized.");
}
