package com.ryokuen.horizon.input;

/**
 * Pure Java 17 multi-modal input synthesizer supporting touch virtual sticks, Android Gamepad
 * dual sticks + analog shoulder triggers (AXIS_RTRIGGER/AXIS_GAS & AXIS_LTRIGGER/AXIS_BRAKE) +
 * digital L2/R2 fallback + D-Pad Hat (AXIS_HAT_X/Y), and Android 17 Desktop Windowing external
 * keyboard (WASD/Arrows + modifiers) with strict focus-loss failsafe reset (Q119:A).
 */
public final class DesktopGamepadInputMapper {
    private static final float STICK_DEADZONE = 0.12f;
    private static final float TRIGGER_DEADZONE = 0.05f;

    // Touch virtual left-stick axes
    private float touchForward = 0f;
    private float touchRight = 0f;

    // Gamepad analog stick, trigger, and D-Pad hat axes
    private float padStickForward = 0f;
    private float padStickRight = 0f;
    private float padHatForward = 0f;
    private float padHatRight = 0f;
    private float padRightTrigger = 0f;
    private float padLeftTrigger = 0f;
    private boolean padR2Digital = false;
    private boolean padL2Digital = false;
    private boolean padSprintHeld = false;

    // External hardware keyboard state (Android 17 Desktop Windowing / Bluetooth keyboard)
    private boolean keyForward = false;
    private boolean keyBackward = false;
    private boolean keyLeft = false;
    private boolean keyRight = false;
    private boolean keySprintHeld = false;
    private boolean keyHandbrakeHeld = false;
    private boolean keyFastTimeHeld = false;

    // HUD / toggle states
    private boolean hudSprintToggle = false;
    private boolean crouchToggle = false;
    private boolean hudFastTimeHeld = false;

    // Pending look deltas & one-shot action pulses
    private float lookDeltaYaw = 0f;
    private float lookDeltaPitch = 0f;
    private boolean vehicleTogglePulse = false;
    private boolean weatherCyclePulse = false;
    private boolean scanPulse = false;

    public void setTouchMove(float forward, float right) {
        touchForward = clampFinite(forward, -1f, 1f);
        touchRight = clampFinite(right, -1f, 1f);
    }

    public void clearTouchMove() {
        touchForward = 0f;
        touchRight = 0f;
    }

    public void addTouchLookDelta(float dYaw, float dPitch) {
        if (Float.isFinite(dYaw)) {
            lookDeltaYaw += dYaw;
        }
        if (Float.isFinite(dPitch)) {
            lookDeltaPitch += dPitch;
        }
    }

    /**
     * Updates gamepad stick, trigger (both AXIS_*TRIGGER and AXIS_GAS/AXIS_BRAKE aliases),
     * and D-Pad hat values from an Android MotionEvent.
     */
    public void updateGamepadMotion(float axisX, float axisY,
                                    float axisZ, float axisRz,
                                    float axisHatX, float axisHatY,
                                    float axisRTrigger, float axisGas,
                                    float axisLTrigger, float axisBrake) {
        padStickRight = applyDeadzone(clampFinite(axisX, -1f, 1f), STICK_DEADZONE);
        padStickForward = -applyDeadzone(clampFinite(axisY, -1f, 1f), STICK_DEADZONE);

        float rx = applyDeadzone(clampFinite(axisZ, -1f, 1f), STICK_DEADZONE);
        float ry = applyDeadzone(clampFinite(axisRz, -1f, 1f), STICK_DEADZONE);
        lookDeltaYaw += rx * 0.045f;
        lookDeltaPitch -= ry * 0.035f;

        padHatRight = applyDeadzone(clampFinite(axisHatX, -1f, 1f), 0.25f);
        padHatForward = -applyDeadzone(clampFinite(axisHatY, -1f, 1f), 0.25f);

        float rawRightTrig = Math.max(clampFinite(axisRTrigger, 0f, 1f), clampFinite(axisGas, 0f, 1f));
        float rawLeftTrig = Math.max(clampFinite(axisLTrigger, 0f, 1f), clampFinite(axisBrake, 0f, 1f));
        padRightTrigger = (rawRightTrig < TRIGGER_DEADZONE) ? 0f : rawRightTrig;
        padLeftTrigger = (rawLeftTrig < TRIGGER_DEADZONE) ? 0f : rawLeftTrig;
    }

    public void setGamepadDigitalTriggers(boolean r2Pressed, boolean l2Pressed) {
        padR2Digital = r2Pressed;
        padL2Digital = l2Pressed;
    }

    public void setGamepadR2(boolean pressed) {
        padR2Digital = pressed;
    }

    public void setGamepadL2(boolean pressed) {
        padL2Digital = pressed;
    }

    public void setGamepadSprint(boolean held) {
        padSprintHeld = held;
    }

    public void setKeyboardMoveKeys(boolean forward, boolean backward, boolean left, boolean right) {
        keyForward = forward;
        keyBackward = backward;
        keyLeft = left;
        keyRight = right;
    }

    public void setKeyForward(boolean held) { keyForward = held; }
    public void setKeyBackward(boolean held) { keyBackward = held; }
    public void setKeyLeft(boolean held) { keyLeft = held; }
    public void setKeyRight(boolean held) { keyRight = held; }
    public void setKeySprint(boolean held) { keySprintHeld = held; }
    public void setKeyHandbrake(boolean held) { keyHandbrakeHeld = held; }
    public void setKeyFastTime(boolean held) { keyFastTimeHeld = held; }

    public void toggleHudSprint() { hudSprintToggle = !hudSprintToggle; }
    public void toggleCrouch() { crouchToggle = !crouchToggle; }
    public void setHudFastTimeHeld(boolean held) { hudFastTimeHeld = held; }
    public void triggerVehicleToggle() { vehicleTogglePulse = true; }
    public void triggerWeatherCycle() { weatherCyclePulse = true; }
    public void triggerScanPulse() { scanPulse = true; }

    /**
     * Failsafe zero-reset invoked on onWindowFocusChanged(false) and onPause() so switching windows
     * in Android 17 Desktop Windowing or App Bubbles never leaves movement/throttle/keys stuck (Q119:A).
     */
    public void resetAllOnFocusLoss() {
        touchForward = 0f;
        touchRight = 0f;
        padStickForward = 0f;
        padStickRight = 0f;
        padHatForward = 0f;
        padHatRight = 0f;
        padRightTrigger = 0f;
        padLeftTrigger = 0f;
        padR2Digital = false;
        padL2Digital = false;
        padSprintHeld = false;
        keyForward = false;
        keyBackward = false;
        keyLeft = false;
        keyRight = false;
        keySprintHeld = false;
        keyHandbrakeHeld = false;
        keyFastTimeHeld = false;
        hudFastTimeHeld = false;
        lookDeltaYaw = 0f;
        lookDeltaPitch = 0f;
        vehicleTogglePulse = false;
        weatherCyclePulse = false;
        scanPulse = false;
    }

    public float getEffectiveMoveForward() {
        float kbFwd = (keyForward ? 1f : 0f) - (keyBackward ? 1f : 0f);
        float trigR = Math.max(padRightTrigger, padR2Digital ? 1f : 0f);
        float trigL = Math.max(padLeftTrigger, padL2Digital ? 1f : 0f);
        float triggerNet = trigR - trigL;
        // Prefer active analog/digital triggers when pressed; otherwise combine keyboard, stick, D-Pad & touch
        if (Math.abs(triggerNet) >= TRIGGER_DEADZONE) {
            return clampFinite(triggerNet, -1f, 1f);
        }
        return clampFinite(kbFwd + padStickForward + padHatForward + touchForward, -1f, 1f);
    }

    public float getEffectiveMoveRight() {
        float kbRight = (keyRight ? 1f : 0f) - (keyLeft ? 1f : 0f);
        return clampFinite(kbRight + padStickRight + padHatRight + touchRight, -1f, 1f);
    }

    public boolean isSprintActive() {
        return hudSprintToggle || padSprintHeld || keySprintHeld;
    }

    public boolean isCrouchOrHandbrakeActive() {
        return crouchToggle || keyHandbrakeHeld;
    }

    public boolean isFastTimeHeld() {
        return hudFastTimeHeld || keyFastTimeHeld;
    }

    public float consumeLookDeltaYaw() {
        float v = lookDeltaYaw;
        lookDeltaYaw = 0f;
        return Float.isFinite(v) ? v : 0f;
    }

    public float consumeLookDeltaPitch() {
        float v = lookDeltaPitch;
        lookDeltaPitch = 0f;
        return Float.isFinite(v) ? v : 0f;
    }

    public boolean consumeVehicleTogglePulse() {
        boolean v = vehicleTogglePulse;
        vehicleTogglePulse = false;
        return v;
    }

    public boolean consumeWeatherCyclePulse() {
        boolean v = weatherCyclePulse;
        weatherCyclePulse = false;
        return v;
    }

    public boolean consumeScanPulse() {
        boolean v = scanPulse;
        scanPulse = false;
        return v;
    }

    private static float clampFinite(float v, float lo, float hi) {
        if (!Float.isFinite(v)) {
            return 0f;
        }
        return Math.max(lo, Math.min(hi, v));
    }

    private static float applyDeadzone(float v, float deadzone) {
        return (Math.abs(v) < deadzone) ? 0f : v;
    }
}
