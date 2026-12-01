package com.ryokuen.horizon;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Context;
import android.content.res.AssetManager;
import android.graphics.Color;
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

import com.ryokuen.horizon.security.KeystoreSaveVault;

/**
 * Ryokuen Horizon Android 16-17+ Native Vulkan Host Activity.
 * - Zero external network permissions (offline-first).
 * - Adaptive layout compatible with Android 16/17 mandatory large-screen resizability.
 * - Touch dual-zone virtual stick + Gyroscope aim + USB/Bluetooth GameController input.
 * - Native-resolution HUD overlay decoupled from internal 3D DRS scaling.
 */
public final class MainActivity extends Activity
        implements SurfaceHolder.Callback, Choreographer.FrameCallback, SensorEventListener {

    static {
        System.loadLibrary("ryokuen_engine");
    }

    private native long nativeCreate(AssetManager assetManager, String cacheDir, long totalRamBytes);
    private native void nativeDestroy(long handle);
    private native boolean nativeSetSurface(long handle, Surface surface);
    private native void nativeResize(long handle, int width, int height);
    private native boolean nativeRenderFrame(long handle);
    private native void nativeSetInput(long handle,
                                       float moveForward, float moveRight,
                                       float lookDeltaYaw, float lookDeltaPitch,
                                       float gyroYawRate, float gyroPitchRate,
                                       boolean sprint, boolean crouch,
                                       boolean toggleVehicle, boolean cycleWeather,
                                       boolean advanceTimeFast);
    private native void nativeOnTrimMemory(long handle, int trimLevel);
    private native String nativeGetTelemetryJson(long handle);
    private native byte[] nativeSerializeSave(long handle);
    private native boolean nativeRestoreSave(long handle, byte[] rawBytes);

    private long engineHandle = 0L;
    private boolean surfaceReady = false;
    private boolean running = false;

    private SurfaceView surfaceView;
    private TextView hudTelemetryView;
    private KeystoreSaveVault saveVault;
    private SensorManager sensorManager;
    private Sensor gyroSensor;

    // Input state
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

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        saveVault = new KeystoreSaveVault(this);
        sensorManager = (SensorManager) getSystemService(Context.SENSOR_SERVICE);
        if (sensorManager != null) {
            gyroSensor = sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        }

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
        byte[] saved = saveVault.loadWithFallback("autosave");
        if (saved != null && engineHandle != 0L) {
            nativeRestoreSave(engineHandle, saved);
        }

        buildAdaptiveLayout();
        configureEdgeToEdgeImmersive();
    }

    private void buildAdaptiveLayout() {
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnTouchListener(this::handleTouch);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        // Top-left native-res minimal telemetry HUD
        hudTelemetryView = new TextView(this);
        hudTelemetryView.setTextColor(Color.argb(230, 195, 245, 255));
        hudTelemetryView.setBackgroundColor(Color.argb(120, 10, 16, 24));
        hudTelemetryView.setPadding(18, 10, 18, 10);
        hudTelemetryView.setTextSize(11f);
        hudTelemetryView.setText("RYOKUEN HORIZON // Initializing Vulkan 1.3 TBDR...");
        FrameLayout.LayoutParams hudLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudLp.setMargins(24, 24, 24, 24);
        root.addView(hudTelemetryView, hudLp);

        // Top-right quick action bar (Weather / Vehicle / Time / Sprint)
        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.addView(createHudButton("WEATHER", v -> weatherCyclePulse = true));
        actions.addView(createHudButton("DRIVE", v -> vehicleTogglePulse = true));
        actions.addView(createHudButton("SPRINT", v -> sprintActive = !sprintActive));
        actions.addView(createHudButton("TIME+", v -> fastTimeHeld = !fastTimeHeld));

        FrameLayout.LayoutParams actLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.END);
        actLp.setMargins(24, 24, 24, 24);
        root.addView(actions, actLp);

        setContentView(root);
    }

    private Button createHudButton(String label, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(11f);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(Color.argb(145, 18, 28, 42));
        b.setPadding(16, 8, 16, 8);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.setMargins(8, 0, 0, 0);
        b.setLayoutParams(lp);
        b.setOnClickListener(listener);
        return b;
    }

    private void configureEdgeToEdgeImmersive() {
        // Android 15/16+ enforces edge-to-edge by default; hide system bars cleanly via WindowInsetsController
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
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_X) {
                weatherCyclePulse = true;
                return true;
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
                sprintActive = true;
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
            // Subtle landscape gyroscope fine-aim assist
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
        if (!running) {
            return;
        }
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

            nativeRenderFrame(engineHandle);

            long nowMs = System.currentTimeMillis();
            if (nowMs - lastHudUpdateMs >= 500L) {
                lastHudUpdateMs = nowMs;
                String json = nativeGetTelemetryJson(engineHandle);
                hudTelemetryView.setText("RYOKUEN HORIZON // " + json);
            }
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    protected void onResume() {
        super.onResume();
        configureEdgeToEdgeImmersive();
        if (sensorManager != null && gyroSensor != null) {
            sensorManager.registerListener(this, gyroSensor, SensorManager.SENSOR_DELAY_GAME);
        }
        running = true;
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    protected void onPause() {
        running = false;
        Choreographer.getInstance().removeFrameCallback(this);
        if (sensorManager != null) {
            sensorManager.unregisterListener(this);
        }
        if (engineHandle != 0L) {
            byte[] payload = nativeSerializeSave(engineHandle);
            if (payload != null) {
                saveVault.saveAtomic("autosave", payload);
            }
        }
        super.onPause();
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
