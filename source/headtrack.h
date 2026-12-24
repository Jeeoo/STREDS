#pragma once
// Face tracking (New 3DS: the inner camera's eye tracking, the qtm:u service), ported from
// The service is connected only while tracking is on (the IR light).
namespace head {
bool init();              // is it there (New 3DS)
void exit();
bool available();
void set(bool on);        // connect / let go
void update(float dt);
bool tracked();
// Where your face is, smoothed: x > 0 right of the screen's centre, y > 0 below where your eyes
// have been lately (tangents of the angle from the camera, about -0.5..0.5).
void offset(float& x, float& y);
}
