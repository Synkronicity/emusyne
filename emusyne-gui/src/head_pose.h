#pragma once
// CoreMotion's CMHeadphoneMotionManager gives the head's attitude as a quaternion that turns the
// head's frame, x out of the right ear, y out of the nose, z up, into a reference frame with z up.
// Its Euler angles: turn left, yaw +; look up, pitch +; drop the right ear, roll +. Pitch and roll
// are held to gravity. Yaw is integrated gyro: zeroed when the headphones connect, then drifting.
//
// AUSpatialMixer HeadYaw / HeadPitch / HeadRoll, degrees: turns the head by yaw, + right, about
// the room's up axis, then by pitch, + up, about the head's right axis, then by roll, + right ear
// down, about its forward axis.
#include <cmath>

#include "helpers/int.h"

struct head_quat {
    f64 w{1}, x{}, y{}, z{};
};

inline head_quat operator*(const head_quat &a, const head_quat &b)
{
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}

inline head_quat head_conjugate(const head_quat &q) { return {q.w, -q.x, -q.y, -q.z}; }

inline bool head_normalize(const head_quat &q, head_quat &out)
{
    const f64 n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (!(n > 1e-9) || !std::isfinite(n)) return false;
    out = {q.w / n, q.x / n, q.y / n, q.z / n};
    return true;
}

inline void head_rotate(const head_quat &q, const f64 v[3], f64 out[3])
{
    const head_quat r = q * head_quat{0.0, v[0], v[1], v[2]} * head_conjugate(q);
    out[0] = r.x;
    out[1] = r.y;
    out[2] = r.z;
}

inline head_quat head_about_up(f64 radians) { return {std::cos(radians * 0.5), 0.0, 0.0, std::sin(radians * 0.5)}; }

inline f64 head_heading(const head_quat &q)
{
    static const f64 right_axis[3]{1, 0, 0}, forward_axis[3]{0, 1, 0};
    f64 f[3], r[3];
    head_rotate(q, forward_axis, f);
    head_rotate(q, right_axis, r);
    if (f[0] * f[0] + f[1] * f[1] > 0.01) return std::atan2(-f[0], f[1]);
    return std::atan2(r[1], r[0]);
}

inline f64 head_wrap(f64 radians) { return std::remainder(radians, 2.0 * M_PI); }

struct head_angles {
    f32 yaw{}, pitch{}, roll{};
};

inline head_angles mixer_head_angles(const head_quat &q_in)
{
    head_quat q;
    if (!head_normalize(q_in, q)) return {};
    static const f64 right_axis[3]{1, 0, 0}, forward_axis[3]{0, 1, 0};
    f64 f[3], r[3];
    head_rotate(q, forward_axis, f);
    head_rotate(q, right_axis, r);
    const f64 yaw = std::atan2(f[0], f[1]);
    const f64 pitch = std::asin(f[2] > 1.0 ? 1.0 : f[2] < -1.0 ? -1.0 : f[2]);
    const f64 r0[3]{std::cos(yaw), -std::sin(yaw), 0.0};
    const f64 u0[3]{r0[1] * f[2] - r0[2] * f[1], r0[2] * f[0] - r0[0] * f[2], r0[0] * f[1] - r0[1] * f[0]};
    const f64 roll = std::atan2(-(r[0] * u0[0] + r[1] * u0[1] + r[2] * u0[2]), r[0] * r0[0] + r[1] * r0[1] + r[2] * r0[2]);
    constexpr f64 degrees = 180.0 / M_PI;
    return {static_cast<f32>(yaw * degrees), static_cast<f32>(pitch * degrees), static_cast<f32>(roll * degrees)};
}

struct head_anchor {
    static constexpr f64 hold_degrees = 8.0;
    static constexpr f64 hold_seconds = 5.0;
    static constexpr f64 follow_seconds = 2.0;
    static constexpr f64 gap_seconds = 0.5;

    enum class take : i32 { none, heading, pose };

    head_quat reference{}, last{};
    head_angles angles{};
    f64 last_time{}, held_heading{}, held_for{};
    take pending{take::heading};
    bool have_last{};

    void recenter(take what)
    {
        if (what == take::pose || pending == take::none) pending = what;
    }

    // The sensor reporting the head changed: the stream moved to the other bud, and its frame may
    // differ from the last one's.
    void carry(const head_quat &q_in)
    {
        head_quat q, turned;
        if (!have_last || !head_normalize(q_in, q)) return;
        const f64 jump = head_wrap(head_heading(q) - head_heading(last));
        if (head_normalize(head_about_up(jump) * reference, turned)) reference = turned;
        held_heading = head_wrap(held_heading + jump);
        last = q;
    }

    head_angles update(const head_quat &q_in, f64 t)
    {
        head_quat q;
        if (!head_normalize(q_in, q)) return angles;
        const f64 heading = head_heading(q);
        if (pending == take::pose) reference = q;
        else if (pending == take::heading) reference = head_about_up(heading);
        f64 dt = have_last ? t - last_time : 0.0;
        if (pending != take::none || dt < 0.0 || dt > gap_seconds) {
            dt = 0.0;
            held_heading = heading;
            held_for = 0.0;
        } else if (std::fabs(head_wrap(heading - held_heading)) > hold_degrees * (M_PI / 180.0)) {
            held_heading = heading;
            held_for = 0.0;
        } else {
            held_for += dt;
        }
        pending = take::none;
        if (held_for >= hold_seconds && dt > 0.0) {
            const f64 off = head_wrap(heading - head_heading(reference));
            head_quat turned;
            if (head_normalize(head_about_up(off * (1.0 - std::exp(-dt / follow_seconds))) * reference, turned))
                reference = turned;
        }
        last = q;
        last_time = t;
        have_last = true;
        angles = mixer_head_angles(head_conjugate(reference) * q);
        return angles;
    }
};
