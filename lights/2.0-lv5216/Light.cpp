/*
 * Copyright (C) 2018 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "LightService"

#include "Light.h"

#include <android-base/logging.h>

#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
using android::hardware::light::V2_0::LightState;

static constexpr int DEFAULT_MAX_BRIGHTNESS = 255;

static uint32_t rgbToBrightness(const LightState& state) {
    uint32_t color = state.color & 0x00ffffff;
    return ((77 * ((color >> 16) & 0xff)) + (150 * ((color >> 8) & 0xff)) +
            (29 * (color & 0xff))) >> 8;
}

static bool isLit(const LightState& state) {
    return (state.color & 0x00ffffff);
}

struct color {
    unsigned int r, g, b;
    float _L, _a, _b;
};

// This hardware only allows primary colors
static struct color colors[] = {
    { 255,   0,   0, 0, 0, 0 }, // red
    { 255, 255,   0, 0, 0, 0 }, // yellow
    {   0, 255,   0, 0, 0, 0 }, // green
    {   0, 255, 255, 0, 0, 0 }, // cyan
    {   0,   0, 255, 0, 0, 0 }, // blue
    { 255,   0, 255, 0, 0, 0 }, // magenta
    { 255, 255, 255, 0, 0, 0 }, // white
    { 127, 127, 127, 0, 0, 0 }, // grey
    {   0,   0,   0, 0, 0, 0 }, // black
};

static constexpr int MAX_COLOR = 9;

// Convert RGB to L*a*b colorspace
// from http://www.brucelindbloom.com
static void rgb2lab(unsigned int R, unsigned int G, unsigned int B,
                    float *_L, float *_a, float *_b) {

    float r, g, b, X, Y, Z, fx, fy, fz, xr, yr, zr;
    float Ls, as, bs;
    float eps = 216.f / 24389.f;
    float k = 24389.f / 27.f;

    float Xr = 0.964221f;  // reference white D50
    float Yr = 1.0f;
    float Zr = 0.825211f;

    // RGB to XYZ
    r = R / 255.f; //R 0..1
    g = G / 255.f; //G 0..1
    b = B / 255.f; //B 0..1

    // assuming sRGB (D65)
    if (r <= 0.04045)
        r = r / 12;
    else
        r = (float) pow((r + 0.055) / 1.055, 2.4);

    if (g <= 0.04045)
        g = g / 12;
    else
        g = (float) pow((g + 0.055) / 1.055, 2.4);

    if (b <= 0.04045)
        b = b / 12;
    else
        b = (float) pow((b + 0.055) / 1.055, 2.4);


    X = 0.436052025f * r + 0.385081593f * g + 0.143087414f * b;
    Y = 0.222491598f * r + 0.71688606f * g + 0.060621486f * b;
    Z = 0.013929122f * r + 0.097097002f * g + 0.71418547f * b;

    // XYZ to Lab
    xr = X / Xr;
    yr = Y / Yr;
    zr = Z / Zr;

    if (xr > eps)
        fx = (float) pow(xr, 1 / 3.);
    else
        fx = (float) ((k * xr + 16.) / 116.);

    if (yr > eps)
        fy = (float) pow(yr, 1 / 3.);
    else
        fy = (float) ((k * yr + 16.) / 116.);

    if (zr > eps)
        fz = (float) pow(zr, 1 / 3.);
    else
        fz = (float) ((k * zr + 16.) / 116);

    Ls = (116 * fy) - 16;
    as = 500 * (fx - fy);
    bs = 200 * (fy - fz);

    *_L = (2.55 * Ls + .5);
    *_a = (as + .5);
    *_b = (bs + .5);
}

// find the color with the shortest distance
static struct color *
nearest_color(unsigned int r, unsigned int g, unsigned int b)
{
    int i = 0;
    float _L, _a, _b;
    double L_dist, a_dist, b_dist, total;
    double distance = 3 * 255;

    struct color *nearest = NULL;

    rgb2lab(r, g, b, &_L, &_a, &_b);

    for (i = 0; i < MAX_COLOR; i++) {
        L_dist = pow(_L - colors[i]._L, 2);
        a_dist = pow(_a - colors[i]._a, 2);
        b_dist = pow(_b - colors[i]._b, 2);
        total = sqrt(L_dist + a_dist + b_dist);
        if (total < distance) {
            nearest = &colors[i];
            distance = total;
        }
    }

    return nearest;
}

//
// LV5216 kernel driver ioctl interface (see leds-lv5216kc.c: LEDLIGHT_*).
// The chip's /dev/leds-ledlight misc device takes a single ioctl carrying
// 5 uint32_t words. Which channel a call applies to, and how the words are
// interpreted, is selected by data[0]:
//
//   LEDLIGHT_PARAM_MLED   (1): data[1] = ctrl_mode_mled   (0 = manual)
//   LEDLIGHT_PARAM_RGB    (2): data[1] = blink_control (0 = manual/gradation)
//                               data[2] = on-time  (ms)
//                               data[3] = off-time (ms)
//                               data[4] = color to show while "off" (0 = dark)
//   LEDLIGHT_PARAM_KEYLED (4): data[1] = ctrl_mode_keyled (0 = manual)
//                               data[2] = keyled_threshold (ALC only, unused
//                                         here since we always run manual)
//
// The actual value (brightness / packed RGB color) is *not* part of the
// ioctl -- it's written afterwards as plain decimal text to the channel's
// LED classdev "brightness" sysfs node, exactly like the stock
// kclightlib_backlight()/kclightlib_keyled() routines in kc_lights.default.so
// do it.
//
static constexpr const char* kLedLightDevice = "/dev/leds-ledlight";

#define LEDLIGHT_IOC_MAGIC 'L'

struct ledlight_ioctl {
    uint32_t data[5];
};

#define LEDLIGHT_SET_PARAM _IOW(LEDLIGHT_IOC_MAGIC, 1, struct ledlight_ioctl)

enum {
    LEDLIGHT_PARAM_MLED = 1,
    LEDLIGHT_PARAM_RGB = 2,
    LEDLIGHT_PARAM_KEYLED = 4,
};

enum {
    LEDLIGHT_CTRL_MODE_MANUAL = 0,
};

enum {
    LEDLIGHT_PATTERN_MANUAL = 0,
};

static void ledlightSetParam(uint32_t data0, uint32_t data1 = 0, uint32_t data2 = 0,
                              uint32_t data3 = 0, uint32_t data4 = 0) {
    int fd = open(kLedLightDevice, O_RDONLY);
    if (fd < 0) {
        LOG(ERROR) << "Failed to open " << kLedLightDevice << ", error=" << errno
                   << " (" << strerror(errno) << ")";
        return;
    }

    struct ledlight_ioctl req = {{data0, data1, data2, data3, data4}};
    if (ioctl(fd, LEDLIGHT_SET_PARAM, &req) < 0) {
        LOG(ERROR) << "LEDLIGHT_SET_PARAM(" << data0 << ") failed, error=" << errno
                   << " (" << strerror(errno) << ")";
    }

    close(fd);
}

}  // anonymous namespace

namespace android {
namespace hardware {
namespace light {
namespace V2_0 {
namespace implementation {

Light::Light(std::pair<std::ofstream, uint32_t>&& lcd_backlight, std::ofstream&& button_backlight,
             std::ofstream&& rgb_led)
    : mLcdBacklight(std::move(lcd_backlight)),
      mButtonBacklight(std::move(button_backlight)),
      mRgbLed(std::move(rgb_led)) {
    auto attnFn(std::bind(&Light::setAttentionLight, this, std::placeholders::_1));
    auto backlightFn(std::bind(&Light::setLcdBacklight, this, std::placeholders::_1));
    auto batteryFn(std::bind(&Light::setBatteryLight, this, std::placeholders::_1));
    auto buttonsFn(std::bind(&Light::setButtonsBacklight, this, std::placeholders::_1));
    auto notifFn(std::bind(&Light::setNotificationLight, this, std::placeholders::_1));
    mLights.emplace(std::make_pair(Type::ATTENTION, attnFn));
    mLights.emplace(std::make_pair(Type::BACKLIGHT, backlightFn));
    mLights.emplace(std::make_pair(Type::BATTERY, batteryFn));
    mLights.emplace(std::make_pair(Type::BUTTONS, buttonsFn));
    mLights.emplace(std::make_pair(Type::NOTIFICATIONS, notifFn));

    for (int i = 0; i < MAX_COLOR; i++) {
        rgb2lab(colors[i].r, colors[i].g, colors[i].b,
                &colors[i]._L, &colors[i]._a, &colors[i]._b);
    }
}

// Methods from ::android::hardware::light::V2_0::ILight follow.
Return<Status> Light::setLight(Type type, const LightState& state) {
    auto it = mLights.find(type);

    if (it == mLights.end()) {
        return Status::LIGHT_NOT_SUPPORTED;
    }

    it->second(state);

    return Status::SUCCESS;
}

Return<void> Light::getSupportedTypes(getSupportedTypes_cb _hidl_cb) {
    std::vector<Type> types;

    for (auto const& light : mLights) {
        types.push_back(light.first);
    }

    _hidl_cb(types);

    return Void();
}

void Light::setAttentionLight(const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);
    mAttentionState = state;
    setSpeakerBatteryLightLocked();
}

void Light::setLcdBacklight(const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);

    uint32_t brightness = rgbToBrightness(state);

    // If max panel brightness is not the default (255),
    // apply linear scaling across the accepted range.
    if (mLcdBacklight.second != DEFAULT_MAX_BRIGHTNESS) {
        int old_brightness = brightness;
        brightness = brightness * mLcdBacklight.second / DEFAULT_MAX_BRIGHTNESS;
        LOG(VERBOSE) << "scaling brightness " << old_brightness << " => " << brightness;
    }
    
    // The MLED channel runs its own auto-brightness (ALC) loop off a photo
    // sensor unless told to run in manual mode; force manual so the value
    // we write below is actually honored.
    ledlightSetParam(LEDLIGHT_PARAM_MLED, LEDLIGHT_CTRL_MODE_MANUAL);

    mLcdBacklight.first << brightness << std::endl;
}

void Light::setButtonsBacklight(const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);

    // The keyled channel is on/off only -- any non-zero value is treated as
    // fully on by the driver.
    bool on = isLit(state);

    ledlightSetParam(LEDLIGHT_PARAM_KEYLED, LEDLIGHT_CTRL_MODE_MANUAL);

    mButtonBacklight << (on ? 255 : 0) << std::endl;
}

void Light::setBatteryLight(const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);
    mBatteryState = state;
    setSpeakerBatteryLightLocked();
}

void Light::setNotificationLight(const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);
    mNotificationState = state;
    setSpeakerBatteryLightLocked();
}

void Light::setSpeakerBatteryLightLocked() {
    if (isLit(mNotificationState)) {
        setSpeakerLightLocked(mNotificationState);
    } else if (isLit(mAttentionState)) {
        setSpeakerLightLocked(mAttentionState);
    } else if (isLit(mBatteryState)) {
        setSpeakerLightLocked(mBatteryState);
    } else {
        // Lights off
        ledlightSetParam(LEDLIGHT_PARAM_RGB, LEDLIGHT_PATTERN_MANUAL, 0, 0, 0);
        mRgbLed << 0 << std::endl;
    }
}

void Light::setSpeakerLightLocked(const LightState& state) {
    int red, green, blue;
    int onMs, offMs;
    uint32_t colorRGB = state.color;

    switch (state.flashMode) {
        case Flash::TIMED:
            onMs = state.flashOnMs;
            offMs = state.flashOffMs;
            break;
        case Flash::NONE:
        default:
            onMs = 0;
            offMs = 0;
            break;
    }

    red = (colorRGB >> 16) & 0xff;
    green = (colorRGB >> 8) & 0xff;
    blue = colorRGB & 0xff;

    if (red || green || blue) {
        // Driver doesn't permit us to set individual duty cycles, so only
        // pick pure colors at max brightness.
        struct color *nearest = nearest_color(red, green, blue);
        red = nearest->r;
        green = nearest->g;
        blue = nearest->b;
    }

    // Program the blink timing (if any) before pushing the color, same
    // ordering the stock library uses for the other channels. The kernel
    // driver internally picks a HW gradation blink, a one-shot HW blink, or
    // a software timer loop depending on the requested period -- the HAL
    // doesn't need to know which.
    if (onMs > 0 && offMs > 0) {
        ledlightSetParam(LEDLIGHT_PARAM_RGB, LEDLIGHT_PATTERN_MANUAL,
                          static_cast<uint32_t>(onMs), static_cast<uint32_t>(offMs),
                          0 /* off color: dark */);
    } else {
        ledlightSetParam(LEDLIGHT_PARAM_RGB, LEDLIGHT_PATTERN_MANUAL, 0, 0, 0);
    }

    uint32_t colorValue = (static_cast<uint32_t>(red) << 16) |
                           (static_cast<uint32_t>(green) << 8) |
                           static_cast<uint32_t>(blue);

    mRgbLed << colorValue << std::endl;
}

}  // namespace implementation
}  // namespace V2_0
}  // namespace light
}  // namespace hardware
}  // namespace android