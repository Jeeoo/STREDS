#include "headtrack.h"

#include <3ds.h>

#include <cmath>
#include <cstring>

#include "applog.h"

namespace head {
namespace {
// qtm:u GetTrackingDataEx reply, as the service sends it.
struct Data {
    u8 headTracked, faceDetected, eyesDetected, unused;
    u8 clamped, pad[3];
    float confidence;
    float eyeCam[2][2];    // -1..1 across the camera picture
    float eyeWorld[2][2];  // tangents of the angle from the camera (x, y)
    float dPitch, dYaw, dRoll;
    s64 tick;
};

Handle s_qtm;
bool s_ok = false, s_on = false, s_open = false, s_tracked = false;
float s_x = 0, s_y = 0, s_cy = 0;

void open(bool on) {
    if (on && !s_open && s_ok) {
        s_open = R_SUCCEEDED(srvGetServiceHandle(&s_qtm, "qtm:u"));
        applog::log("face tracking: %s", s_open ? "on" : "service would not connect");
    } else if (!on && s_open) {
        svcCloseHandle(s_qtm);
        s_open = false;
        applog::log("face tracking: off");
    }
}

bool read(Data& d) {
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0x2, 2, 0);  // GetTrackingDataEx(prediction time 0 = now)
    cmd[1] = 0;
    cmd[2] = 0;
    if (R_FAILED(svcSendSyncRequest(s_qtm)) || R_FAILED((Result)cmd[1])) return false;
    memcpy(&d, &cmd[2], sizeof d);
    return true;
}
}  // namespace

bool init() {
    // qtm (face tracking) exists only on New 3DS / New 2DS: never ask for it elsewhere, an Old 3DS has no such
    // service and the request can wait for it forever (black screen at start)
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    s_ok = n3ds && R_SUCCEEDED(srvGetServiceHandle(&s_qtm, "qtm:u"));
    if (s_ok) svcCloseHandle(s_qtm);
    applog::log("face tracking: %s", s_ok ? "available" : "not available (Old 3DS / 2DS)");
    return s_ok;
}

void exit() {
    open(false);
    s_on = false;
}

bool available() { return s_ok; }

void set(bool on) {
    on = on && s_ok;
    if (on == s_on) return;
    open(on);
    s_on = on && s_open;
}

void update(float dt) {
    float tx = 0, ty = 0;
    s_tracked = false;
    Data d;
    if (s_on && read(d) && d.headTracked && d.confidence > 0.05f) {
        s_tracked = true;
        float rx = (d.eyeWorld[0][0] + d.eyeWorld[1][0]) * 0.5f;
        float ry = (d.eyeWorld[0][1] + d.eyeWorld[1][1]) * 0.5f;
        // People hold the console at different angles: "level" is where the eyes have been lately.
        s_cy += (ry - s_cy) * (1 - expf(-dt / 3.0f));
        tx = rx;
        ty = -(ry - s_cy);
    }
    float e = 1 - expf(-dt * 12.0f);  // smooth, but quick; eases back to the middle when lost
    s_x += (tx - s_x) * e;
    s_y += (ty - s_y) * e;
}

bool tracked() { return s_tracked; }

void offset(float& x, float& y) {
    x = s_on ? s_x : 0;
    y = s_on ? s_y : 0;
}
}  // namespace head
