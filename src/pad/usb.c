#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <orbis/libkernel.h>
#include <orbis/_types/errors.h>
#include <orbis/_types/pad.h>

#include "pad.h"
#include "user.h"
#include "utils.h"

// ساختارهای داده کیبورد و موس PS4 (برای خواندن امن با بافر ۶۴ بایتی)
typedef struct SceKeyboardData {
    uint8_t leftControl;
    uint8_t leftShift;
    uint8_t leftAlt;
    uint8_t leftGUI;
    uint8_t rightControl;
    uint8_t rightShift;
    uint8_t rightAlt;
    uint8_t rightGUI;
    uint8_t reserved;
    uint8_t keyCode[6];
    uint32_t timestamp;
} SceKeyboardData;

typedef struct SceMouseData {
    uint8_t buttons;
    int8_t x;
    int8_t y;
    int8_t z;
    int8_t w;
    uint8_t reserved[3];
    uint32_t timestamp;
} SceMouseData;

// نوع اشاره‌گر توابع ماژول‌های کیبورد و موس
typedef int32_t (*FnKeyboardInit)(void);
typedef int32_t (*FnKeyboardOpen)(int32_t userId, int32_t type, int32_t index, void *param);
typedef int32_t (*FnKeyboardRead)(int32_t handle, void *data, int32_t count);
typedef int32_t (*FnKeyboardReadState)(int32_t handle, void *data);
typedef int32_t (*FnKeyboardClose)(int32_t handle);

typedef int32_t (*FnMouseInit)(void);
typedef int32_t (*FnMouseOpen)(int32_t userId, int32_t type, int32_t index, void *param);
typedef int32_t (*FnMouseRead)(int32_t handle, void *data, int32_t count);
typedef int32_t (*FnMouseReadState)(int32_t handle, void *data);
typedef int32_t (*FnMouseClose)(int32_t handle);

static bool usbInitialized = false;

static FnKeyboardInit fnKeyboardInit = NULL;
static FnKeyboardOpen fnKeyboardOpen = NULL;
static FnKeyboardRead fnKeyboardRead = NULL;
static FnKeyboardReadState fnKeyboardReadState = NULL;
static FnKeyboardClose fnKeyboardClose = NULL;

static FnMouseInit fnMouseInit = NULL;
static FnMouseOpen fnMouseOpen = NULL;
static FnMouseRead fnMouseRead = NULL;
static FnMouseReadState fnMouseReadState = NULL;
static FnMouseClose fnMouseClose = NULL;

static int32_t keyboardHandle = -1;
static int32_t mouseHandle = -1;

static uint8_t kbdLast[64];
static uint8_t mouseButtons = 0;

static int32_t loadSystemModule(const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "/%s/common/lib/%s", sceKernelGetFsSandboxRandomWord(), name);

    int32_t mod = sceKernelLoadStartModule(path, 0, 0, 0, 0, 0);
    if (mod < 0) {
        final_printf("[RemotePad] sceKernelLoadStartModule(%s) failed: 0x%08X\n", name, mod);
        int32_t prxMod = 0;
        if (sys_dynlib_load_prx(path, &prxMod) == 0 && prxMod >= 0) {
            mod = prxMod;
            final_printf("[RemotePad] sys_dynlib_load_prx(%s) ok (handle %d)\n", name, mod);
        } else {
            final_printf("[RemotePad] sys_dynlib_load_prx(%s) failed\n", name);
            return -1;
        }
    } else {
        final_printf("[RemotePad] loaded %s (handle %d)\n", name, mod);
    }
    return mod;
}

static void *resolveSymbol(int32_t mod, const char *name, bool required) {
    void *addr = NULL;
    int32_t ret = sceKernelDlsym(mod, name, &addr);
    if (ret != SCE_OK || addr == NULL) {
        if (required)
            final_printf("[RemotePad] sceKernelDlsym(%s) failed: 0x%08X\n", name, ret);
        return NULL;
    }
    return addr;
}

static bool keyDownRaw(const uint8_t *raw, uint8_t code) {
    const SceKeyboardData *kbd = (const SceKeyboardData *) raw;
    for (int i = 0; i < 6; i++) {
        if (kbd->keyCode[i] == code)
            return true;
    }
    // پشتیبانی از چیدمان فشرده HID (کدها از بایت ۲ شروع می‌شوند)
    // در چیدمان عادی PS4 بایت‌های ۲ تا ۷ فقط ۰ یا ۱ هستند و هرگز با کد کلید (>= 4) برابر نمی‌شوند
    for (int i = 0; i < 6; i++) {
        if (raw[2 + i] == code)
            return true;
    }
    return false;
}

static int32_t usbInit(RemotePadDriverPtr driver) {
    (void) driver;
    if (usbInitialized)
        return 0;

    int32_t kbdMod = loadSystemModule("libSceKeyboard.sprx");
    if (kbdMod >= 0) {
        fnKeyboardInit = (FnKeyboardInit) resolveSymbol(kbdMod, "sceKeyboardInit", true);
        fnKeyboardOpen = (FnKeyboardOpen) resolveSymbol(kbdMod, "sceKeyboardOpen", true);
        fnKeyboardRead = (FnKeyboardRead) resolveSymbol(kbdMod, "sceKeyboardRead", true);
        fnKeyboardReadState = (FnKeyboardReadState) resolveSymbol(kbdMod, "sceKeyboardReadState", false);
        fnKeyboardClose = (FnKeyboardClose) resolveSymbol(kbdMod, "sceKeyboardClose", true);
    }

    int32_t mouseMod = loadSystemModule("libSceMouse.sprx");
    if (mouseMod >= 0) {
        fnMouseInit = (FnMouseInit) resolveSymbol(mouseMod, "sceMouseInit", true);
        fnMouseOpen = (FnMouseOpen) resolveSymbol(mouseMod, "sceMouseOpen", true);
        fnMouseRead = (FnMouseRead) resolveSymbol(mouseMod, "sceMouseRead", true);
        fnMouseReadState = (FnMouseReadState) resolveSymbol(mouseMod, "sceMouseReadState", false);
        fnMouseClose = (FnMouseClose) resolveSymbol(mouseMod, "sceMouseClose", true);
    }

    int32_t userId = 0;
    RemoteUserService *userService = getRemoteUserService();
    if (userService != NULL && userService->system != NULL && userService->system->getLoginUserIdList != NULL) {
        OrbisUserServiceLoginUserIdList list;
        memset(&list, 0, sizeof(list));
        if (userService->system->getLoginUserIdList(&list) == SCE_OK) {
            for (int i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
                if (list.userId[i] != 0 && list.userId[i] != ORBIS_USER_SERVICE_USER_ID_INVALID) {
                    userId = list.userId[i];
                    break;
                }
            }
        }
    }

    if (fnKeyboardInit != NULL)
        fnKeyboardInit();
    if (fnMouseInit != NULL)
        fnMouseInit();

    if (fnKeyboardOpen != NULL) {
        keyboardHandle = fnKeyboardOpen(userId, 0, 0, NULL);
        if (keyboardHandle < 0 && userId != 0)
            keyboardHandle = fnKeyboardOpen(0, 0, 0, NULL);
        if (keyboardHandle < 0)
            final_printf("[RemotePad] sceKeyboardOpen failed: 0x%08X\n", keyboardHandle);
        else
            final_printf("[RemotePad] keyboard opened (handle %d)\n", keyboardHandle);
    }

    if (fnMouseOpen != NULL) {
        mouseHandle = fnMouseOpen(userId, 0, 0, NULL);
        if (mouseHandle < 0 && userId != 0)
            mouseHandle = fnMouseOpen(0, 0, 0, NULL);
        if (mouseHandle < 0)
            final_printf("[RemotePad] sceMouseOpen failed: 0x%08X\n", mouseHandle);
        else
            final_printf("[RemotePad] mouse opened (handle %d)\n", mouseHandle);
    }

    if (keyboardHandle >= 0 || mouseHandle >= 0) {
        RemotePadService *padService = getRemotePadService();
        if (padService != NULL && padService->setDeviceConnected != NULL) {
            for (int i = 0; i < REMOTE_PAD_MAX_PADS; i++)
                padService->setDeviceConnected(i, true);
        }
    }

    usbInitialized = true;
    return 0;
}

static int32_t usbTerm(RemotePadDriverPtr driver) {
    (void) driver;

    if (keyboardHandle >= 0 && fnKeyboardClose != NULL) {
        fnKeyboardClose(keyboardHandle);
        keyboardHandle = -1;
    }
    if (mouseHandle >= 0 && fnMouseClose != NULL) {
        fnMouseClose(mouseHandle);
        mouseHandle = -1;
    }

    RemotePadService *padService = getRemotePadService();
    if (padService != NULL && padService->setDeviceConnected != NULL) {
        for (int i = 0; i < REMOTE_PAD_MAX_PADS; i++)
            padService->setDeviceConnected(i, false);
    }

    usbInitialized = false;
    return 0;
}

static int32_t usbReadState(RemotePad *pad, OrbisPadData *data) {
    if (data == NULL)
        return ORBIS_PAD_ERROR_INVALID_ARG;

    emptyPadData(data);

    if (pad != NULL) {
        bool connected = isPadConnected(pad->index);
        data->connected = connected ? 1 : 0;
        data->count = pad->connectCount ? pad->connectCount : (connected ? 1 : 0);
    }

    // خواندن کیبورد (تا ۱۶ نمونه در هر فراخوانی)
    if (keyboardHandle >= 0 && (fnKeyboardRead != NULL || fnKeyboardReadState != NULL)) {
        for (int i = 0; i < 16; i++) {
            uint8_t tmp[64];
            memset(tmp, 0, sizeof(tmp));
            int32_t ret = 0;
            if (fnKeyboardReadState != NULL) {
                ret = fnKeyboardReadState(keyboardHandle, tmp);
            } else if (fnKeyboardRead != NULL) {
                ret = fnKeyboardRead(keyboardHandle, tmp, 1);
            } else {
                break;
            }
            if (ret <= 0)
                break;
            memcpy(kbdLast, tmp, sizeof(kbdLast));
            if (fnKeyboardReadState != NULL)
                break;
        }
    }

    // خواندن موس (تا ۳۲ نمونه در هر فراخوانی)
    int32_t dx = 0;
    int32_t dy = 0;
    if (mouseHandle >= 0 && (fnMouseRead != NULL || fnMouseReadState != NULL)) {
        for (int i = 0; i < 32; i++) {
            uint8_t tmp[64];
            memset(tmp, 0, sizeof(tmp));
            int32_t ret = 0;
            if (fnMouseReadState != NULL) {
                ret = fnMouseReadState(mouseHandle, tmp);
            } else if (fnMouseRead != NULL) {
                ret = fnMouseRead(mouseHandle, tmp, 1);
            } else {
                break;
            }
            if (ret <= 0)
                break;
            SceMouseData *m = (SceMouseData *) tmp;
            mouseButtons = m->buttons;
            dx += m->x;
            dy += m->y;
            if (fnMouseReadState != NULL)
                break;
        }
    }

    uint32_t buttons = 0;
    uint8_t l2 = 0;
    uint8_t r2 = 0;

    // مودیفایرهای کیبورد (پشتیبانی از هر دو چیدمان)
    const uint8_t *kraw = kbdLast;
    const SceKeyboardData *kbd = (const SceKeyboardData *) kraw;
    uint8_t modByte = kraw[0];
    bool leftCtrl = kbd->leftControl != 0 || (modByte & 0x01) != 0;
    bool leftShift = kbd->leftShift != 0 || (modByte & 0x02) != 0;
    bool rightShift = kbd->rightShift != 0 || (modByte & 0x20) != 0;

    // WASD -> استیک چپ
    bool w = keyDownRaw(kraw, 0x1A);
    bool s = keyDownRaw(kraw, 0x16);
    bool a = keyDownRaw(kraw, 0x04);
    bool d = keyDownRaw(kraw, 0x07);
    if (a) data->leftStick.x = 0;
    else if (d) data->leftStick.x = 255;
    if (w) data->leftStick.y = 0;
    else if (s) data->leftStick.y = 255;

    // حرکت موس -> استیک راست
    if (dx != 0 || dy != 0) {
        int32_t rx = 128 + dx * 4;
        int32_t ry = 128 + dy * 4;
        if (rx < 0) rx = 0;
        if (rx > 255) rx = 255;
        if (ry < 0) ry = 0;
        if (ry > 255) ry = 255;
        data->rightStick.x = (uint8_t) rx;
        data->rightStick.y = (uint8_t) ry;
    }

    // دکمه‌های موس
    if (mouseButtons & 0x01) { // کلیک چپ -> R2 (شلیک)
        buttons |= ORBIS_PAD_BUTTON_R2;
        r2 = 255;
    }
    if (mouseButtons & 0x02) { // کلیک راست -> L2 (هدف‌گیری)
        buttons |= ORBIS_PAD_BUTTON_L2;
        l2 = 255;
    }
    if (mouseButtons & 0x04) { // کلیک وسط -> R3
        buttons |= ORBIS_PAD_BUTTON_R3;
    }

    // دکمه‌های کیبورد
    if (leftShift || rightShift)
        buttons |= ORBIS_PAD_BUTTON_L3; // دویدن
    if (leftCtrl)
        buttons |= ORBIS_PAD_BUTTON_CIRCLE; // خم شدن / لغو
    if (keyDownRaw(kraw, 0x2C) || keyDownRaw(kraw, 0x28)) // Space یا Enter -> Cross
        buttons |= ORBIS_PAD_BUTTON_CROSS;
    if (keyDownRaw(kraw, 0x08) || keyDownRaw(kraw, 0x15) || keyDownRaw(kraw, 0x18)) // E / R / U -> Triangle
        buttons |= ORBIS_PAD_BUTTON_TRIANGLE;
    if (keyDownRaw(kraw, 0x09) || keyDownRaw(kraw, 0x14)) // F / Q -> Square
        buttons |= ORBIS_PAD_BUTTON_SQUARE;
    if (keyDownRaw(kraw, 0x2B)) // Tab -> L1
        buttons |= ORBIS_PAD_BUTTON_L1;
    if (keyDownRaw(kraw, 0x1D) || keyDownRaw(kraw, 0x13)) // Z / P -> R1
        buttons |= ORBIS_PAD_BUTTON_R1;
    if (keyDownRaw(kraw, 0x29) || keyDownRaw(kraw, 0x35)) // Escape یا ` -> Options
        buttons |= ORBIS_PAD_BUTTON_OPTIONS;
    if (keyDownRaw(kraw, 0x52) || keyDownRaw(kraw, 0x60)) // جهت بالا یا Numpad8 -> D-pad Up
        buttons |= ORBIS_PAD_BUTTON_UP;
    if (keyDownRaw(kraw, 0x51) || keyDownRaw(kraw, 0x5A)) // جهت پایین یا Numpad2 -> D-pad Down
        buttons |= ORBIS_PAD_BUTTON_DOWN;
    if (keyDownRaw(kraw, 0x50) || keyDownRaw(kraw, 0x5C)) // جهت چپ یا Numpad4 -> D-pad Left
        buttons |= ORBIS_PAD_BUTTON_LEFT;
    if (keyDownRaw(kraw, 0x4F) || keyDownRaw(kraw, 0x5E)) // جهت راست یا Numpad6 -> D-pad Right
        buttons |= ORBIS_PAD_BUTTON_RIGHT;

    data->buttons = buttons;
    if (l2 > 0)
        data->analogButtons.l2 = l2;
    if (r2 > 0)
        data->analogButtons.r2 = r2;

    return SCE_OK;
}

static int32_t usbRead(RemotePad *pad, OrbisPadData *data, int32_t count) {
    if (data == NULL || count <= 0)
        return ORBIS_PAD_ERROR_INVALID_ARG;
    int32_t ret = usbReadState(pad, data);
    if (ret != SCE_OK)
        return ret;
    return 1;
}

const struct RemotePadDriver usbDriver = {
        .name = "usb",
        .init = usbInit,
        .term = usbTerm,
        .read = usbRead,
        .readState = usbReadState,
};
