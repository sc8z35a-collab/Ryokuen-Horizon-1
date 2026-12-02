package com.ryokuen.horizon.haptics;

import android.content.Context;
import android.os.Build;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;

/**
 * Tactile feedback controller targeting POCO F7's X-axis linear vibration motor (Phase 16 Q131:A).
 * Probes Android 16 (API 36) areEnvelopeEffectsSupported() before using BasicEnvelopeBuilder,
 * terminates every envelope at 0.0f amplitude (>=20ms segments) for LRA active braking,
 * filters NaN/Inf intensities, and rate-limits per-channel Binder IPC calls.
 */
public final class HapticsEngine {
    private final Vibrator vibrator;
    private final boolean hasAmplitudeControl;
    private final boolean supportsEnvelopes;
    private final HapticsRateLimiter rateLimiter = new HapticsRateLimiter();

    public HapticsEngine(Context context) {
        VibratorManager vm = (VibratorManager) context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
        this.vibrator = (vm != null) ? vm.getDefaultVibrator() : null;
        this.hasAmplitudeControl = (this.vibrator != null && this.vibrator.hasAmplitudeControl());
        boolean envSupported = false;
        if (this.vibrator != null && Build.VERSION.SDK_INT >= 36) {
            try {
                envSupported = this.vibrator.areEnvelopeEffectsSupported();
            } catch (RuntimeException ignored) {
                envSupported = false;
            }
        }
        this.supportsEnvelopes = envSupported;
    }

    public void playGearShiftPulse() {
        if (vibrator == null || !vibrator.hasVibrator()) return;
        if (!rateLimiter.allowTrigger(HapticsRateLimiter.Channel.GEAR_SHIFT, SystemClock.elapsedRealtime())) return;
        if (Build.VERSION.SDK_INT >= 36 && supportsEnvelopes && hasAmplitudeControl) {
            try {
                // Android 16 BasicEnvelopeBuilder mandates 0.0f terminal intensity (active braking, >=20ms per segment)
                VibrationEffect effect = new VibrationEffect.BasicEnvelopeBuilder()
                        .setInitialSharpness(0.75f)
                        .addControlPoint(0.85f, 0.85f, 22L)
                        .addControlPoint(0.25f, 0.45f, 22L)
                        .addControlPoint(0.0f, 0.20f, 24L)
                        .build();
                safeVibrate(effect);
                return;
            } catch (RuntimeException ignored) {
                // Fallback if OEM actuator rejects envelope control points
            }
        }
        safeVibrate(VibrationEffect.createOneShot(28L, VibrationEffect.DEFAULT_AMPLITUDE));
    }

    public void playImpactThud(float intensity01) {
        if (vibrator == null || !vibrator.hasVibrator()) return;
        if (!rateLimiter.allowTrigger(HapticsRateLimiter.Channel.IMPACT, SystemClock.elapsedRealtime())) return;
        final float clamped = HapticsRateLimiter.sanitizeIntensity01(intensity01, 0.15f);
        if (Build.VERSION.SDK_INT >= 36 && supportsEnvelopes && hasAmplitudeControl) {
            try {
                VibrationEffect effect = new VibrationEffect.BasicEnvelopeBuilder()
                        .setInitialSharpness(0.45f)
                        .addControlPoint(clamped, 0.50f, 35L)
                        .addControlPoint(0.0f, 0.20f, 65L)
                        .build();
                safeVibrate(effect);
                return;
            } catch (RuntimeException ignored) {
                // Fallback below
            }
        }
        int amp = Math.max(32, Math.min(255, Math.round(clamped * 255f)));
        safeVibrate(VibrationEffect.createOneShot(45L, hasAmplitudeControl ? amp : VibrationEffect.DEFAULT_AMPLITUDE));
    }

    public void playUiClick() {
        if (vibrator == null || !vibrator.hasVibrator()) return;
        if (!rateLimiter.allowTrigger(HapticsRateLimiter.Channel.UI_CLICK, SystemClock.elapsedRealtime())) return;
        safeVibrate(VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK));
    }

    private void safeVibrate(VibrationEffect effect) {
        if (vibrator == null || effect == null) return;
        try {
            vibrator.vibrate(effect);
        } catch (RuntimeException ignored) {
            // Fail-safe (includes SecurityException): never crash gameplay loop if OEM/policy blocks vibration
        }
    }
}
