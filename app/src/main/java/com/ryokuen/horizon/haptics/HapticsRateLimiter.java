package com.ryokuen.horizon.haptics;

/**
 * Pure-JVM testable per-channel haptic cooldown rate limiter and intensity sanitizer (Phase 16 Q131:A).
 * Prevents continuous gameplay collision/drift loops from flooding Android's VibratorManagerService
 * with high-frequency Binder IPC calls while filtering NaN/Inf amplitudes before API invocation.
 */
public final class HapticsRateLimiter {
    public enum Channel {
        GEAR_SHIFT(75L),
        IMPACT(50L),
        UI_CLICK(30L);

        private final long cooldownMs;

        Channel(long cooldownMs) {
            this.cooldownMs = cooldownMs;
        }

        public long cooldownMs() {
            return cooldownMs;
        }
    }

    private final long[] lastTriggerMs = new long[Channel.values().length];
    private final boolean[] hasTriggered = new boolean[Channel.values().length];

    public synchronized boolean allowTrigger(Channel channel, long nowMs) {
        if (channel == null) {
            return false;
        }
        final int idx = channel.ordinal();
        if (!hasTriggered[idx]) {
            hasTriggered[idx] = true;
            lastTriggerMs[idx] = nowMs;
            return true;
        }
        final long elapsed = nowMs - lastTriggerMs[idx];
        // Handle monotonic clock reset/regression safely without permanent lockout
        if (elapsed < 0L || elapsed >= channel.cooldownMs()) {
            lastTriggerMs[idx] = nowMs;
            return true;
        }
        return false;
    }

    public synchronized void reset() {
        for (int i = 0; i < hasTriggered.length; i++) {
            hasTriggered[i] = false;
            lastTriggerMs[i] = 0L;
        }
    }

    public static float sanitizeIntensity01(float rawIntensity, float minFloor) {
        final float safeFloor = Float.isFinite(minFloor) ? Math.max(0.0f, Math.min(1.0f, minFloor)) : 0.15f;
        if (!Float.isFinite(rawIntensity)) {
            return safeFloor;
        }
        return Math.max(safeFloor, Math.min(1.0f, rawIntensity));
    }
}
