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
 * memory-kill self-diagnosis bridge (Q52:A, Q118:A).
 * - Uses strict runtime API level guard + reflection so the APK compiles cleanly with compileSdk 36
 *   while detecting Android 17 QPR2 REASON_MEMORY_LIMITER, earlier "MemoryLimiter:AnonSwap", and
 *   REASON_LOW_MEMORY kills at startup to engage conservative streaming memory budgets.
 */
public final class AnomalyProfilerBridge {
    public enum ExitDiagnosis {
        NORMAL,
        LOW_MEMORY,
        MEMORY_LIMITER
    }

    private boolean registered = false;

    /**
     * Pure classifier exposed public static for Host JDK 17 JVM verification without Android runtime mocking.
     * Matches Android 17 QPR2 REASON_MEMORY_LIMITER (resolved reflectively when present), earlier Android 17
     * REASON_OTHER with "MemoryLimiter:AnonSwap" description, and REASON_LOW_MEMORY (3).
     */
    public static ExitDiagnosis classifyExitReason(int reasonCode,
                                                   String description,
                                                   int memoryLimiterReasonCode) {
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
        if (reasonCode == ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE &&
                (descLower.contains("memory") || descLower.contains("swap") || descLower.contains("rss"))) {
            return ExitDiagnosis.LOW_MEMORY;
        }
        return ExitDiagnosis.NORMAL;
    }

    /**
     * Queries ActivityManager.getHistoricalProcessExitReasons() on startup (API 30+, guaranteed on minSdk 35+)
     * to detect silent prior-session LMK or Android 17 MemoryLimiter process terminations (Q118:A).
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
            return classifyExitReason(latest.getReason(), latest.getDescription(), memLimiterCode);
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
        try {
            Class<?> pmClass = Class.forName("android.os.ProfilingManager");
            Object pm = context.getSystemService(pmClass);
            if (pm == null) {
                return false;
            }

            // Register result consumer to react immediately when OS emits an anomaly diagnostic
            Executor directExecutor = Runnable::run;
            Consumer<Object> listener = result -> onMemoryAnomaly.run();
            Method registerMethod = pmClass.getMethod(
                    "registerForAllProfilingResults", Executor.class, Consumer.class);
            registerMethod.invoke(pm, directExecutor, listener);

            // Attach TRIGGER_TYPE_ANOMALY via ProfilingTrigger.Builder when available on API 37+
            Class<?> triggerClass = Class.forName("android.os.ProfilingTrigger");
            int anomalyType = triggerClass.getField("TRIGGER_TYPE_ANOMALY").getInt(null);
            Class<?> builderClass = Class.forName("android.os.ProfilingTrigger$Builder");
            Object builder = builderClass.getConstructor(int.class).newInstance(anomalyType);
            Object trigger = builderClass.getMethod("build").invoke(builder);
            Method addTriggers = pmClass.getMethod("addProfilingTriggers", List.class);
            addTriggers.invoke(pm, Collections.singletonList(trigger));

            registered = true;
            return true;
        } catch (ReflectiveOperationException | RuntimeException ignored) {
            registered = false;
            return false;
        }
    }

    public boolean isRegistered() {
        return registered;
    }
}
