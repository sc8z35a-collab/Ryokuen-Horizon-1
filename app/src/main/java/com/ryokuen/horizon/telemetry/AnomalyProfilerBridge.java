package com.ryokuen.horizon.telemetry;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.os.Build;

import java.lang.reflect.Method;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.Executor;
import java.util.function.Consumer;

/**
 * Android 17 (API 37+) ProfilingManager TRIGGER_TYPE_ANOMALY & ApplicationExitInfo startup
 * memory-kill self-diagnosis bridge (Q52:A, Q118:A, Q137:A).
 * - Dispatches ProfilingManager callbacks strictly onto Context.getMainExecutor() and exposes
 *   unregister(Context) called before nativeDestroy() to eliminate cross-thread Binder UAF and Activity leaks.
 * - Enforces a 24-hour ApplicationExitInfo timestamp recency window and classifies REASON_SIGNALED + SIGKILL
 *   on devices where ActivityManager.isLowMemoryKillReportSupported() is false.
 */
public final class AnomalyProfilerBridge {
    public static final long DEFAULT_MAX_EXIT_AGE_MS = 24L * 60L * 60L * 1000L;
    public static final int SIGKILL_STATUS = 9;

    public enum ExitDiagnosis {
        NORMAL,
        LOW_MEMORY,
        MEMORY_LIMITER
    }

    private boolean registered = false;
    private Object profilingManagerRef = null;
    private Consumer<Object> registeredListener = null;

    /**
     * Backward-compatible pure classifier overload assuming fresh event and LMK reporting enabled.
     */
    public static ExitDiagnosis classifyExitReason(int reasonCode,
                                                   String description,
                                                   int memoryLimiterReasonCode) {
        return classifyExitReason(reasonCode, description, memoryLimiterReasonCode,
                0, true, 0L, 0L, 0L);
    }

    /**
     * Full pure classifier exposed public static for Host JDK 17 JVM verification (Q118:A, Q137:A):
     * - Rejects stale historical exits older than maxAgeMs when maxAgeMs > 0 and exitTimestampMs > 0.
     * - Detects Android 17 QPR2 REASON_MEMORY_LIMITER, "MemoryLimiter:AnonSwap", REASON_LOW_MEMORY,
     *   REASON_EXCESSIVE_RESOURCE_USAGE (memory/swap/rss), and REASON_SIGNALED + SIGKILL(9) when
     *   ActivityManager.isLowMemoryKillReportSupported() is false.
     */
    public static ExitDiagnosis classifyExitReason(int reasonCode,
                                                   String description,
                                                   int memoryLimiterReasonCode,
                                                   int exitStatus,
                                                   boolean lowMemoryKillReportSupported,
                                                   long exitTimestampMs,
                                                   long nowMs,
                                                   long maxAgeMs) {
        if (maxAgeMs > 0L && exitTimestampMs > 0L && nowMs >= exitTimestampMs) {
            long ageMs = nowMs - exitTimestampMs;
            if (ageMs > maxAgeMs) {
                return ExitDiagnosis.NORMAL;
            }
        }
        if (memoryLimiterReasonCode >= 0 && reasonCode == memoryLimiterReasonCode) {
            return ExitDiagnosis.MEMORY_LIMITER;
        }
        String descLower = (description != null) ? description.toLowerCase(Locale.ROOT) : "";
        if (descLower.contains("memorylimiter") || descLower.contains("reason_memory_limiter")) {
            return ExitDiagnosis.MEMORY_LIMITER;
        }
        if (reasonCode == ApplicationExitInfo.REASON_LOW_MEMORY) {
            return ExitDiagnosis.LOW_MEMORY;
        }
        if (!lowMemoryKillReportSupported &&
                reasonCode == ApplicationExitInfo.REASON_SIGNALED &&
                exitStatus == SIGKILL_STATUS) {
            return ExitDiagnosis.LOW_MEMORY;
        }
        if (reasonCode == ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE &&
                (descLower.contains("memory") || descLower.contains("swap") || descLower.contains("rss"))) {
            return ExitDiagnosis.LOW_MEMORY;
        }
        return ExitDiagnosis.NORMAL;
    }

    /**
     * Queries ActivityManager.getHistoricalProcessExitReasons() on startup (API 30+, guaranteed on minSdk 35+)
     * with a 24-hour recency window and !isLowMemoryKillReportSupported() SIGKILL fallback (Q118:A, Q137:A).
     */
    public ExitDiagnosis inspectPreviousExitReason(Context context) {
        if (context == null) {
            return ExitDiagnosis.NORMAL;
        }
        try {
            ActivityManager am = (ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE);
            if (am == null) {
                return ExitDiagnosis.NORMAL;
            }
            List<ApplicationExitInfo> reasons =
                    am.getHistoricalProcessExitReasons(context.getPackageName(), 0, 5);
            if (reasons == null || reasons.isEmpty()) {
                return ExitDiagnosis.NORMAL;
            }
            int memLimiterCode = resolveReasonMemoryLimiterConstant();
            ApplicationExitInfo latest = reasons.get(0);
            if (latest == null) {
                return ExitDiagnosis.NORMAL;
            }
            boolean lmkSupported = ActivityManager.isLowMemoryKillReportSupported();
            return classifyExitReason(
                    latest.getReason(),
                    latest.getDescription(),
                    memLimiterCode,
                    latest.getStatus(),
                    lmkSupported,
                    latest.getTimestamp(),
                    System.currentTimeMillis(),
                    DEFAULT_MAX_EXIT_AGE_MS);
        } catch (RuntimeException ignored) {
            return ExitDiagnosis.NORMAL;
        }
    }

    private static int resolveReasonMemoryLimiterConstant() {
        try {
            return ApplicationExitInfo.class.getField("REASON_MEMORY_LIMITER").getInt(null);
        } catch (ReflectiveOperationException | RuntimeException ignored) {
            return -1;
        }
    }

    public boolean registerIfSupported(Context context, Runnable onMemoryAnomaly) {
        if (context == null || onMemoryAnomaly == null) {
            return false;
        }
        if (Build.VERSION.SDK_INT < 37) {
            return false;
        }
        unregister(context);
        try {
            Class<?> pmClass = Class.forName("android.os.ProfilingManager");
            Object pm = context.getSystemService(pmClass);
            if (pm == null) {
                return false;
            }

            // Route ProfilingManager callbacks strictly onto the main UI executor to serialize with
            // MainActivity.onDestroy() / nativeDestroy() and eliminate cross-thread native UAF (Q137:A).
            Executor mainExecutor = context.getMainExecutor();
            Consumer<Object> listener = result -> {
                if (registered) {
                    onMemoryAnomaly.run();
                }
            };
            Method registerMethod = pmClass.getMethod(
                    "registerForAllProfilingResults", Executor.class, Consumer.class);
            registerMethod.invoke(pm, mainExecutor, listener);

            // Attach TRIGGER_TYPE_ANOMALY via ProfilingTrigger.Builder when available on API 37+
            Class<?> triggerClass = Class.forName("android.os.ProfilingTrigger");
            int anomalyType = triggerClass.getField("TRIGGER_TYPE_ANOMALY").getInt(null);
            Class<?> builderClass = Class.forName("android.os.ProfilingTrigger$Builder");
            Object builder = builderClass.getConstructor(int.class).newInstance(anomalyType);
            Object trigger = builderClass.getMethod("build").invoke(builder);
            Method addTriggers = pmClass.getMethod("addProfilingTriggers", List.class);
            addTriggers.invoke(pm, Collections.singletonList(trigger));

            profilingManagerRef = pm;
            registeredListener = listener;
            registered = true;
            return true;
        } catch (ReflectiveOperationException | RuntimeException ignored) {
            profilingManagerRef = null;
            registeredListener = null;
            registered = false;
            return false;
        }
    }

    /**
     * Unregisters the ProfilingManager listener and releases all Activity callback references prior to nativeDestroy().
     */
    public void unregister(Context context) {
        registered = false;
        Object pm = profilingManagerRef;
        Consumer<Object> listener = registeredListener;
        profilingManagerRef = null;
        registeredListener = null;
        if (pm == null || listener == null) {
            return;
        }
        try {
            Class<?> pmClass = Class.forName("android.os.ProfilingManager");
            Method unregisterMethod = pmClass.getMethod("unregisterForAllProfilingResults", Consumer.class);
            unregisterMethod.invoke(pm, listener);
        } catch (ReflectiveOperationException | RuntimeException ignored) {
            // Safe best-effort teardown across API revisions
        }
    }

    public boolean isRegistered() {
        return registered;
    }
}
