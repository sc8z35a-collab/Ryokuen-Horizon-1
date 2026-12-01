package com.ryokuen.horizon.telemetry;

import android.content.Context;
import android.os.Build;

import java.lang.reflect.Method;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.Executor;
import java.util.function.Consumer;

/**
 * Android 17 (API 37+) ProfilingManager TRIGGER_TYPE_ANOMALY bridge (Q52:A / Idea 2).
 * Uses strict runtime API level guard + reflection so the APK compiles cleanly with
 * compileSdk 36 and runs fail-safe on Android 15/16 while hooking Android 17 pre-OOM
 * memory anomaly notifications to trigger RenderGraph mip/cache self-healing purge.
 */
public final class AnomalyProfilerBridge {
    private boolean registered = false;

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
