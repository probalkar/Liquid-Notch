#pragma once
#include <cmath>

struct SpringFloat {
    float value = 0.0f;
    float target = 0.0f;
    float velocity = 0.0f;
    float stiffness = 320.0f; // Higher = snappier response
    float damping = 28.0f;    // Slightly underdamped for subtle liquid bounce

    void snap(float v) noexcept {
        value = target = v;
        velocity = 0.0f;
    }

    void step(float dt) noexcept {
        if (dt > 0.05f) dt = 0.05f; // Clamp frame spikes
        const float force = (target - value) * stiffness;
        const float accel = force - velocity * damping;
        velocity += accel * dt;
        value += velocity * dt;

        if (is_settled()) {
            value = target;
            velocity = 0.0f;
        }
    }

    bool is_settled() const noexcept {
        return std::fabs(target - value) < 0.15f && std::fabs(velocity) < 0.5f;
    }
};