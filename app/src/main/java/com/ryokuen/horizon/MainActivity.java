package com.ryokuen.horizon;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.GameManager;
import android.app.GameState;
import android.content.Context;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Insets;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Bundle;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.ryokuen.horizon.haptics.HapticsEngine;
import com.ryokuen.horizon.security.KeystoreSaveVault;
import com.ryokuen.horizon.telemetry.AnomalyProfilerBridge;

/**
 * Ryokuen Horizon Android 16-17+ Native Vulkan Host Activity (Phase 13).
 * - Offline-first (NO INTERNET/dangerous permissions; normal VIBRATE only).
 * - Sky/Road/Fog Physical Coherence (unobstructed sky LUT, underpass dry-asphalt shelter, zero-UBO lightning irradiance)
 *   + Zero-Alloc Spatial Grid & Reactive Traffic Emergency Braking/Horn & Pedestrian Vehicle Evasion
 *   + Save Schema v4 (FIPS 180-4 SHA-256 + collider-safe vehicle pose) + Monotonic RGEN v1 .gen Upgrade Lock.
 * - Android 16 BasicEnvelopeBuilder velocity-scaled haptics + Android 17 PQC ML-DSA-65 Save Vault,
 *   Background Audio Hardening + AAudio hot-plug recovery, dynamic WindowInsets
 *   (displayCutout | captionBar | systemGestures), density/fontScale config continuity & TRIGGER_TYPE_ANOMALY.
 * - Android Game State API (GameManager.setGameState) synchronized with 3x3 arena streaming state.
 * - Act 5 three-branch verdict HUD panel + tamper-recovery status banner.
 */
public final class MainActivity extends Activity
        implements SurfaceHolder.Callback, Choreographer.FrameCallback, SensorEventListener {

    static {
        // Static APK-embedded native library load only (Android 17 Safer Native DCL compliant; never System.load)
        System.loadLibrary("ryokuen_engine");
    }

    private native long nativeCreate(AssetManager assetManager, String cacheDir, long totalRamBytes);
    private native void nativeDestroy(long handle);
    private native void nativeSetAudioActive(long handle, boolean active);
    private native boolean nativeSetSurface(long handle, Surface surface);
    private native void nativeResize(long handle, int width, int height);
    private native int nativeRenderFrame(long handle);
    private native void nativeSetInput(long handle,
                                       float moveForward, float moveRight,
                                       float lookDeltaYaw, float lookDeltaPitch,
                                       float gyroYawRate, float gyroPitchRate,
                                       boolean sprint, boolean crouch,
                                       boolean toggleVehicle, boolean cycleWeather,
                                       boolean advanceTimeFast);
    private native void nativeTriggerScanPulse(long handle);
    private native boolean nativeSelectVerdict(long handle, int verdictCode);
    private native void nativeNoteTamperRecovery(long handle);
    private native void nativeOnMemoryAnomaly(long handle);
    private native void nativeOnTrimMemory(long handle, int trimLevel);
    private native String nativeGetTelemetryJson(long handle);
    private native byte[] nativeSerializeSave(long handle);
    private native boolean nativeRestoreSave(long handle, byte[] rawBytes);

    private long engineHandle = 0L;
    private boolean surfaceReady = false;
    private boolean running = false;
    private boolean activityResumed = false;
    private boolean audioActive = false;
    private boolean verdictPanelVisible = false;

    private FrameLayout rootLayout;
    private SurfaceView surfaceView;
    private TextView hudTelemetryView;
    private LinearLayout actionsPanel;
    private LinearLayout verdictPanel;
    private KeystoreSaveVault saveVault;
    private HapticsEngine hapticsEngine;
    private AnomalyProfilerBridge anomalyProfilerBridge;
    private GameManager gameManager;
    private SensorManager sensorManager;
    private Sensor gyroSensor;

    private int lastGameStateMode = -1;
    private boolean lastGameStateLoading = false;
    private String vaultStatusTag = "";

    private int movePointerId = -1;
    private float moveOriginX = 0f;
    private float moveOriginY = 0f;
    private int lookPointerId = -1;
    private float lastLookX = 0f;
    private float lastLookY = 0f;

    private float moveForward = 0f;
    private float moveRight = 0f;
    private float lookDeltaYaw = 0f;
    private float lookDeltaPitch = 0f;
    private float gyroYawRate = 0f;
    private float gyroPitchRate = 0f;
    private boolean sprintActive = false;
    private boolean crouchActive = false;
    private boolean vehicleTogglePulse = false;
    private boolean weatherCyclePulse = false;
    private boolean fastTimeHeld = false;
    private long lastHudUpdateMs = 0L;
    private long lastDriftHapticMs = 0L;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        saveVault = new KeystoreSaveVault(this);
        hapticsEngine = new HapticsEngine(this);
        anomalyProfilerBridge = new AnomalyProfilerBridge();
        gameManager = getSystemService(GameManager.class);
        sensorManager = (SensorManager) getSystemService(Context.SENSOR_SERVICE);
        if (sensorManager != null) {
            gyroSensor = sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        }

        updateGameState(true, GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE);

        long totalRamBytes = 12L * 1024L * 1024L * 1024L;
        ActivityManager am = (ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
        if (am != null) {
            ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            if (mi.totalMem > 0L) {
                totalRamBytes = mi.totalMem;
            }
        }

        engineHandle = nativeCreate(getAssets(), getCacheDir().getAbsolutePath(), totalRamBytes);
        anomalyProfilerBridge.registerIfSupported(this, () -> {
            if (engineHandle != 0L) {
                nativeOnMemoryAnomaly(engineHandle);
            }
        });

        KeystoreSaveVault.LoadResult loadRes = saveVault.loadWithDiagnostics("autosave");
        if (loadRes.plaintext != null && engineHandle != 0L) {
            boolean restored = nativeRestoreSave(engineHandle, loadRes.plaintext);
            if (!restored) {
                nativeNoteTamperRecovery(engineHandle);
                vaultStatusTag = "[SAVE REJECTED -> FRESH] ";
            } else if (loadRes.recoveredFromBackup) {
                nativeNoteTamperRecovery(engineHandle);
                vaultStatusTag = "[BACKUP V" + loadRes.envelopeVersion + " RECOVERED] ";
            } else if (loadRes.envelopeVersion == 3) {
                vaultStatusTag = "[PQC-V3] ";
            }
        } else if (loadRes.tamperDetected && engineHandle != 0L) {
            nativeNoteTamperRecovery(engineHandle);
            vaultStatusTag = "[VAULT TAMPER -> FRESH] ";
        }

        buildAdaptiveLayout();
        configureEdgeToEdgeImmersive();
    }

    private void updateGameState(boolean isLoading, int mode) {
        if (gameManager == null) {
            return;
        }
        if (mode == lastGameStateMode && isLoading == lastGameStateLoading) {
            return; // Deduplicate IPC calls to avoid Android 17 excessive Binder anomaly triggers
        }
        lastGameStateMode = mode;
        lastGameStateLoading = isLoading;
        try {
            gameManager.setGameState(new GameState(isLoading, mode));
        } catch (RuntimeException ignored) {
            // Non-fatal if OEM ROM restricts GameManager state transitions
        }
    }

    private void setForegroundAudioActive(boolean requestedActive) {
        boolean allowed = requestedActive && activityResumed && hasWindowFocus();
        if (allowed == audioActive || engineHandle == 0L) {
            return;
        }
        audioActive = allowed;
        nativeSetAudioActive(engineHandle, audioActive);
    }

    private void applyVerdictSelection(int verdictCode) {
        if (engineHandle == 0L) {
            return;
        }
        if (nativeSelectVerdict(engineHandle, verdictCode)) {
            hapticsEngine.playImpactThud(0.8f);
            verdictPanelVisible = false;
            if (verdictPanel != null) {
                verdictPanel.setVisibility(View.GONE);
            }
            byte[] payload = nativeSerializeSave(engineHandle);
            if (payload != null) {
                saveVault.saveAtomic("autosave", payload);
            }
        }
    }

    private void buildAdaptiveLayout() {
        rootLayout = new FrameLayout(this);
        rootLayout.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnTouchListener(this::handleTouch);
        rootLayout.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        hudTelemetryView = new TextView(this);
        hudTelemetryView.setTextColor(Color.argb(230, 195, 245, 255));
        hudTelemetryView.setBackgroundColor(Color.argb(128, 10, 16, 24));
        hudTelemetryView.setPadding(18, 10, 18, 10);
        hudTelemetryView.setTextSize(11f);
        hudTelemetryView.setText("RYOKUEN HORIZON // " + vaultStatusTag + "Phase 13 SkyFlash+ReactiveAI+SaveV4+RgenLock Ready");
        FrameLayout.LayoutParams hudLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudLp.setMargins(24, 24, 24, 24);
        rootLayout.addView(hudTelemetryView, hudLp);

        actionsPanel = new LinearLayout(this);
        actionsPanel.setOrientation(LinearLayout.HORIZONTAL);
        actionsPanel.addView(createHudButton("SCAN", v -> {
            if (engineHandle != 0L) {
                nativeTriggerScanPulse(engineHandle);
            }
            hapticsEngine.playUiClick();
        }));
        actionsPanel.addView(createHudButton("WEATHER", v -> {
            weatherCyclePulse = true;
            hapticsEngine.playUiClick();
        }));
        actionsPanel.addView(createHudButton("DRIVE", v -> {
            vehicleTogglePulse = true;
            hapticsEngine.playGearShiftPulse();
        }));
        actionsPanel.addView(createHudButton("DRIFT/CR", v -> {
            crouchActive = !crouchActive;
            hapticsEngine.playUiClick();
        }));
        actionsPanel.addView(createHudButton("SPRINT", v -> {
            sprintActive = !sprintActive;
            hapticsEngine.playUiClick();
        }));
        actionsPanel.addView(createHudButton("TIME+", v -> {
            fastTimeHeld = !fastTimeHeld;
            hapticsEngine.playUiClick();
        }));

        FrameLayout.LayoutParams actLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.END);
        actLp.setMargins(24, 24, 24, 24);
        rootLayout.addView(actionsPanel, actLp);

        // Act 5 Three-Branch Verdict Modal Bar (hidden until all 6 Civic Grid nodes are decrypted, Q68:A)
        verdictPanel = new LinearLayout(this);
        verdictPanel.setOrientation(LinearLayout.HORIZONTAL);
        verdictPanel.setBackgroundColor(Color.argb(190, 14, 22, 34));
        verdictPanel.setPadding(16, 12, 16, 12);
        verdictPanel.setVisibility(View.GONE);
        verdictPanel.addView(createHudButton("1: BROADCAST", v -> applyVerdictSelection(1)));
        verdictPanel.addView(createHudButton("2: BARGAIN", v -> applyVerdictSelection(2)));
        verdictPanel.addView(createHudButton("3: BURY", v -> applyVerdictSelection(3)));

        FrameLayout.LayoutParams verdictLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        verdictLp.setMargins(24, 24, 24, 36);
        rootLayout.addView(verdictPanel, verdictLp);

        // Android 15-17 Edge-to-Edge dynamic safe-insets: displayCutout | captionBar | systemGestures (Q87:A)
        rootLayout.setOnApplyWindowInsetsListener((view, windowInsets) -> {
            Insets safe = windowInsets.getInsets(
                    WindowInsets.Type.displayCutout()
                            | WindowInsets.Type.captionBar()
                            | WindowInsets.Type.systemGestures());
            int basePad = Math.max(16, Math.round(12f * getResources().getDisplayMetrics().density));
            applyHudSafeMargins(hudTelemetryView, safe.left + basePad, safe.top + basePad, basePad, basePad);
            applyHudSafeMargins(actionsPanel, basePad, safe.top + basePad, safe.right + basePad, basePad);
            applyHudSafeMargins(verdictPanel,
                    safe.left + basePad, basePad, safe.right + basePad, safe.bottom + basePad);
            return windowInsets;
        });

        setContentView(rootLayout);
        rootLayout.requestApplyInsets();
    }

    private void applyHudSafeMargins(View target, int left, int top, int right, int bottom) {
        if (target == null) {
            return;
        }
        if (target.getLayoutParams() instanceof FrameLayout.LayoutParams lp) {
            if (lp.leftMargin != left || lp.topMargin != top || lp.rightMargin != right || lp.bottomMargin != bottom) {
                lp.setMargins(left, top, right, bottom);
                target.setLayoutParams(lp);
            }
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        configureEdgeToEdgeImmersive();
        if (rootLayout != null) {
            rootLayout.requestApplyInsets();
        }
    }

    private Button createHudButton(String label, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(11f);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(Color.argb(145, 18, 28, 42));
        b.setPadding(14, 8, 14, 8);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.setMargins(8, 0, 0, 0);
        b.setLayoutParams(lp);
        b.setOnClickListener(listener);
        return b;
    }

    private void configureEdgeToEdgeImmersive() {
        WindowInsetsController controller = getWindow().getInsetsController();
        if (controller != null) {
            controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            controller.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    private boolean handleTouch(View view, MotionEvent event) {
        final int action = event.getActionMasked();
        final int idx = event.getActionIndex();
        final int pointerId = event.getPointerId(idx);
        final float halfWidth = view.getWidth() * 0.5f;

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                float x = event.getX(idx);
                float y = event.getY(idx);
                if (x < halfWidth && movePointerId == -1) {
                    movePointerId = pointerId;
                    moveOriginX = x;
                    moveOriginY = y;
                } else if (x >= halfWidth && lookPointerId == -1) {
                    lookPointerId = pointerId;
                    lastLookX = x;
                    lastLookY = y;
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < event.getPointerCount(); i++) {
                    int id = event.getPointerId(i);
                    float x = event.getX(i);
                    float y = event.getY(i);
                    if (id == movePointerId) {
                        float maxRadius = Math.max(view.getHeight() * 0.16f, 120f);
                        moveRight = clamp((x - moveOriginX) / maxRadius, -1f, 1f);
                        moveForward = clamp((moveOriginY - y) / maxRadius, -1f, 1f);
                    } else if (id == lookPointerId) {
                        float dx = x - lastLookX;
                        float dy = y - lastLookY;
                        lastLookX = x;
                        lastLookY = y;
                        lookDeltaYaw += dx * 0.0038f;
                        lookDeltaPitch -= dy * 0.0032f;
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (pointerId == movePointerId || action == MotionEvent.ACTION_CANCEL) {
                    movePointerId = -1;
                    moveForward = 0f;
                    moveRight = 0f;
                }
                if (pointerId == lookPointerId || action == MotionEvent.ACTION_CANCEL) {
                    lookPointerId = -1;
                }
                return true;
            }
            default:
                return false;
        }
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK &&
                event.getAction() == MotionEvent.ACTION_MOVE) {
            moveRight = applyDeadzone(event.getAxisValue(MotionEvent.AXIS_X), 0.12f);
            moveForward = -applyDeadzone(event.getAxisValue(MotionEvent.AXIS_Y), 0.12f);
            float rx = applyDeadzone(event.getAxisValue(MotionEvent.AXIS_Z), 0.12f);
            float ry = applyDeadzone(event.getAxisValue(MotionEvent.AXIS_RZ), 0.12f);
            lookDeltaYaw += rx * 0.045f;
            lookDeltaPitch -= ry * 0.035f;
            return true;
        }
        return super.onGenericMotionEvent(event);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) {
            if (keyCode == KeyEvent.KEYCODE_BUTTON_Y) {
                vehicleTogglePulse = true;
                hapticsEngine.playGearShiftPulse();
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_X) {
                weatherCyclePulse = true;
                hapticsEngine.playUiClick();
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
                sprintActive = true;
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_R1) {
                if (engineHandle != 0L) {
                    nativeTriggerScanPulse(engineHandle);
                }
                hapticsEngine.playUiClick();
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_B) {
                crouchActive = !crouchActive;
                return true;
            }
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
            sprintActive = false;
            return true;
        }
        return super.onKeyUp(keyCode, event);
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        if (event.sensor.getType() == Sensor.TYPE_GYROSCOPE && event.values.length >= 2) {
            gyroYawRate = -event.values[0] * 0.18f;
            gyroPitchRate = event.values[1] * 0.18f;
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
        // No-op
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        if (engineHandle != 0L) {
            updateGameState(true, GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE);
            surfaceReady = nativeSetSurface(engineHandle, holder.getSurface());
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (engineHandle != 0L && surfaceReady) {
            nativeResize(engineHandle, width, height);
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        if (engineHandle != 0L) {
            nativeSetSurface(engineHandle, null);
        }
    }

    @Override
    public void doFrame(long frameTimeNanos) {
        if (!running) return;
        if (engineHandle != 0L && surfaceReady) {
            nativeSetInput(engineHandle,
                    moveForward, moveRight,
                    lookDeltaYaw, lookDeltaPitch,
                    gyroYawRate, gyroPitchRate,
                    sprintActive, crouchActive,
                    vehicleTogglePulse, weatherCyclePulse, fastTimeHeld);
            lookDeltaYaw = 0f;
            lookDeltaPitch = 0f;
            vehicleTogglePulse = false;
            weatherCyclePulse = false;

            int frameFlags = nativeRenderFrame(engineHandle);
            long nowMs = System.currentTimeMillis();
            int quantizedImpact = (frameFlags >>> 8) & 0xF;
            float impactStrength = (quantizedImpact > 0) ? clamp(quantizedImpact / 15.0f, 0.15f, 1.0f) : 0.45f;
            boolean heavyCollision = (quantizedImpact >= 9);
            if ((frameFlags & 4) != 0) {
                hapticsEngine.playImpactThud(0.75f);
            } else if ((frameFlags & 1) != 0) {
                hapticsEngine.playGearShiftPulse();
            } else if ((frameFlags & 2) != 0 && (heavyCollision || (nowMs - lastDriftHapticMs) > 220L)) {
                lastDriftHapticMs = nowMs;
                hapticsEngine.playImpactThud(impactStrength);
            }

            // Couple Android Game State API isLoading with live 3x3 arena DMA streaming (Q69:A)
            boolean streamingBusy = (frameFlags & 8) != 0;
            updateGameState(streamingBusy, GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE);

            // Toggle Act 5 three-branch verdict bar without per-frame layout invalidation (Q68:A)
            boolean shouldShowVerdict = (frameFlags & 16) != 0;
            if (shouldShowVerdict != verdictPanelVisible && verdictPanel != null) {
                verdictPanelVisible = shouldShowVerdict;
                verdictPanel.setVisibility(shouldShowVerdict ? View.VISIBLE : View.GONE);
            }

            if (nowMs - lastHudUpdateMs >= 400L) {
                lastHudUpdateMs = nowMs;
                hudTelemetryView.setText("RYOKUEN HORIZON // " + vaultStatusTag + nativeGetTelemetryJson(engineHandle));
            }
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        // Android 17 Background Audio Hardening: restrict AAudio strictly to focused foreground state (Q67:A)
        setForegroundAudioActive(hasFocus);
    }

    @Override
    protected void onResume() {
        super.onResume();
        activityResumed = true;
        configureEdgeToEdgeImmersive();
        if (sensorManager != null && gyroSensor != null) {
            sensorManager.registerListener(this, gyroSensor, SensorManager.SENSOR_DELAY_GAME);
        }
        setForegroundAudioActive(true);
        updateGameState(false, GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE);
        running = true;
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    protected void onPause() {
        running = false;
        activityResumed = false;
        Choreographer.getInstance().removeFrameCallback(this);
        if (sensorManager != null) {
            sensorManager.unregisterListener(this);
        }
        setForegroundAudioActive(false);
        updateGameState(false, GameState.MODE_NONE);
        if (engineHandle != 0L) {
            byte[] payload = nativeSerializeSave(engineHandle);
            if (payload != null) {
                saveVault.saveAtomic("autosave", payload);
            }
        }
        super.onPause();
    }

    @Override
    protected void onStop() {
        activityResumed = false;
        setForegroundAudioActive(false);
        updateGameState(false, GameState.MODE_NONE);
        super.onStop();
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (engineHandle != 0L) {
            nativeOnTrimMemory(engineHandle, level);
        }
    }

    @Override
    protected void onDestroy() {
        setForegroundAudioActive(false);
        if (engineHandle != 0L) {
            nativeDestroy(engineHandle);
            engineHandle = 0L;
        }
        super.onDestroy();
    }

    private static float clamp(float v, float lo, float hi) {
        return Math.max(lo, Math.min(hi, v));
    }

    private static float applyDeadzone(float v, float deadzone) {
        return (Math.abs(v) < deadzone) ? 0f : v;
    }
}
