package com.psprecomp.vcs;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.DateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

public final class MainActivity extends Activity implements SurfaceHolder.Callback {
    static { System.loadLibrary("vcs_android"); }
    private static native String nativeStatus();
    private static native void nativeSetSurface(Surface surface);
    private static native void nativeSetPaused(boolean paused);
    private static native void nativeSetDisplaySize(int width, int height);
    private static native void nativeSetInput(int buttons, int analogX, int analogY,
                                              boolean accelerate, boolean brake);
    private static native void nativeStartGame(String gameRoot, String appDataDirectory,
                                               int imageFd, String decryptedElf);
    private static native void nativeStopGame();
    private static native String nativeSaveState(boolean save, String file);
    private static native void nativeAddCameraMotion(float dx, float dy);
    private static native void nativeSetCameraStick(int x, int y);
    private static native void nativeSetLanguage(String language);
    private static native boolean nativeGameRunning();
    private static native void nativeSetGpuDriver(String driverDir, String libraryName, String hookDir);
    private static native boolean nativeGpuDriverFailed();
    private static native void nativeApplyGraphicsSettings();
    private static native String nativeGpuDeviceSummary();

    private static final int REQUEST_GPU_DRIVER = 1;
    private static final int REQUEST_IMPORT_SAVES = 2;
    private static final int REQUEST_GAME_IMAGE = 3;
    private GpuDrivers gpuDrivers;
    private ControllerMapping mapping;
    // The game stops while the app is in the background and while anything
    // (the menu, a dialog, the notification shade) has the window's focus.
    private boolean backgrounded, focusLost;
    private boolean installing, gamePromptShown;
    private boolean gpuFallbackShown;
    // When the game first presented a frame, for clearing the driver crash guard.
    private long runningSince;
    private static final long GPU_DRIVER_TRUST_MS = 10_000;

    // Touch camera: screen pixels to the mouse counts the camera curve expects,
    // scaled by density so a drag of the same length turns the same on any panel.
    private static final float TOUCH_CAMERA_COUNTS_PER_DP = 4.0f;
    // Drag distance multipliers; the sticks' full-speed point moves inwards
    // with the same setting (see stickCameraValue).
    private static final float[] CAMERA_SENSITIVITY_SCALES = {0.5f, 1f, 1.6f, 2.5f, 4f};
    private int cameraSensitivity = 2;
    // Camera stick from the touch right stick and from a controller, -127..127
    // each; whichever is deflected further is sent.
    private int touchCameraX, touchCameraY, padCameraX, padCameraY;
    private int sentCameraX, sentCameraY;

    private static final int STATE_SLOTS = 3;
    private boolean stateBusy;

    private static final String CONFIG_FILE = "VCSNative.ini";

    private SurfaceView surfaceView;
    private TouchControlsView controls;
    private TextView statusView;
    private boolean surfaceReady, startRequested, permissionPrompted;
    private long gameStartAt;
    private int panelWidth, panelHeight;

    // Touch and physical-controller state, merged in pushInput(): either can
    // drive the game, and a pad does not have to fight the touch overlay.
    private int touchButtons, touchAnalogX = 128, touchAnalogY = 128;
    private int padButtons, padHatButtons;
    private float padStickX, padStickY;
    private static final float PAD_DEAD_ZONE = 0.18f;
    // Hardware keyboard and mouse, bound like the desktop host (display_window.cpp).
    private int keyboardButtons, mouseButtons;
    private boolean keyW, keyA, keyS, keyD, keyWalk;
    private final Handler handler = new Handler();
    private final Runnable statusPoll = new Runnable() {
        @Override public void run() {
            if (statusView != null) {
                String status = nativeStatus();
                statusView.setText(status);
                boolean running = nativeGameRunning();
                if (running && runningSince == 0) runningSince = SystemClock.uptimeMillis();
                if (running && SystemClock.uptimeMillis() - runningSince > GPU_DRIVER_TRUST_MS)
                    clearGpuDriverGuard();
                if (running && !gpuFallbackShown && nativeGpuDriverFailed()) {
                    gpuFallbackShown = true;
                    Toast.makeText(MainActivity.this, R.string.gpu_driver_fallback, Toast.LENGTH_LONG).show();
                }
                statusView.setVisibility(running && SystemClock.uptimeMillis() - gameStartAt > 6000
                    ? View.GONE : View.VISIBLE);
            }
            handler.postDelayed(this, 1000);
        }
    };

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        // Native messages follow the app's resources: Spanish on a Spanish
        // system, English everywhere else (res/values is the English default).
        nativeSetLanguage(getResources().getConfiguration().getLocales().get(0).getLanguage());
        gpuDrivers = new GpuDrivers(this);
        mapping = new ControllerMapping(this);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            // Draw under the camera cutout too; the controls steer clear of it themselves.
            getWindow().getAttributes().layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        }
        hideSystemBars();
        setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);

        // The panel's real size, landscape, for InternalResolutionMode=Desktop ("native").
        DisplayMetrics metrics = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(metrics);
        panelWidth = Math.max(metrics.widthPixels, metrics.heightPixels);
        panelHeight = Math.min(metrics.widthPixels, metrics.heightPixels);
        nativeSetDisplaySize(panelWidth, panelHeight);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        cameraSensitivity = Math.max(0, Math.min(CAMERA_SENSITIVITY_SCALES.length - 1,
            getSharedPreferences("controls", Context.MODE_PRIVATE).getInt("camera_sensitivity", 2)));
        surfaceView = new GameSurface();
        // A mouse is captured on its first click, as on the desktop, and then
        // its motion turns the camera instead of moving a pointer.
        surfaceView.setFocusable(true);
        surfaceView.setFocusableInTouchMode(true);
        surfaceView.setOnCapturedPointerListener((view, event) -> {
            float dx = 0f, dy = 0f;
            for (int h = 0; h < event.getHistorySize(); ++h) {
                dx += event.getHistoricalX(h);
                dy += event.getHistoricalY(h);
            }
            dx += event.getX();
            dy += event.getY();
            if (dx != 0f || dy != 0f) nativeAddCameraMotion(dx, dy);
            handleMouse(event);
            return true;
        });
        surfaceView.getHolder().setFormat(PixelFormat.RGBA_8888);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT, Gravity.CENTER));

        controls = new TouchControlsView(this, new TouchControlsView.Listener() {
            @Override public void onInput(int buttons, int analogX, int analogY,
                                          boolean accelerate, boolean brake) {
                touchButtons = buttons;
                touchAnalogX = analogX;
                touchAnalogY = analogY;
                pushInput();
            }
            @Override public void onSettingsRequested() {
                showSettingsDialog();
            }
            @Override public void onSaveStateRequested() {
                showSaveStateDialog();
            }
            @Override public void onCameraMotion(float dx, float dy) {
                float scale = TOUCH_CAMERA_COUNTS_PER_DP / getResources().getDisplayMetrics().density
                    * CAMERA_SENSITIVITY_SCALES[cameraSensitivity];
                nativeAddCameraMotion(dx * scale, dy * scale);
            }
            @Override public void onCameraStick(float x, float y) {
                touchCameraX = stickCameraValue(x);
                touchCameraY = stickCameraValue(y);
                pushCamera();
            }
            @Override public void onEditModeChanged(boolean editing) {
                if (editing) statusView.setVisibility(View.GONE);
            }
        });
        root.addView(controls, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        controls.setMode(getSharedPreferences("controls", Context.MODE_PRIVATE)
            .getInt("touch_mode", TouchControlsView.MODE_AUTO));

        statusView = new TextView(this);
        statusView.setTextColor(Color.WHITE);
        statusView.setTextSize(13);
        statusView.setPadding(18, 10, 18, 10);
        statusView.setBackgroundColor(0x99000000);
        statusView.setMaxLines(2);
        FrameLayout.LayoutParams statusParams = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        root.addView(statusView, statusParams);
        setContentView(root);
        handler.post(statusPoll);
    }

    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
            View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
        else releaseAllInput(); // a dialog takes the key-ups of buttons held now
        focusLost = !hasFocus;
        updatePaused();
    }

    @Override protected void onResume() {
        super.onResume();
        backgrounded = false;
        updatePaused();
        maybeStartGame();
    }

    /** Back opens the menu (and leaves control editing); the menu has Quit. */
    @Override public void onBackPressed() {
        if (controls != null && controls.isEditing()) {
            controls.setEditMode(false);
            return;
        }
        showSettingsDialog();
    }

    @Override protected void onPause() {
        releaseAllInput();
        // Locked screen or another app in front: the game stops at its next
        // frame instead of playing on unseen (and draining the battery).
        backgrounded = true;
        updatePaused();
        super.onPause();
    }

    private void updatePaused() {
        nativeSetPaused(backgrounded || focusLost);
    }

    /** Nothing may stay held while the game cannot see the button come up. */
    private void releaseAllInput() {
        padButtons = padHatButtons = keyboardButtons = mouseButtons = 0;
        padStickX = padStickY = 0f;
        touchCameraX = touchCameraY = padCameraX = padCameraY = 0;
        pushCamera();
        keyW = keyA = keyS = keyD = keyWalk = false;
        if (controls != null) controls.releaseAll();
        pushInput();
    }

    /** The shared-storage folder older versions read the game from: VCS/ or LCS/. */
    private static File legacyGameRoot() {
        return new File(Environment.getExternalStorageDirectory(), BuildConfig.GAME_FOLDER);
    }

    private static boolean hasFileAccess() {
        return Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager();
    }

    /**
     * The game's folder: the copy installed from a disc image, else the
     * shared-storage folder of earlier versions (which needs file access).
     * Null when neither is there.
     */
    private File findGameRoot() {
        if (GameInstaller.isInstalled(this)) return GameInstaller.installedRoot(this);
        File legacy = legacyGameRoot();
        if (hasFileAccess() && new File(legacy, "PSP_GAME/SYSDIR/EBOOT_DECRYPTED.ELF").isFile()) return legacy;
        return null;
    }

    private boolean imageMissingShown;

    private void maybeStartGame() {
        if (startRequested || !surfaceReady || installing) return;
        // The chosen disc image, read as it is.
        Uri image = GameInstaller.imageUri(this);
        if (image != null) {
            int fd = GameInstaller.openImage(this, image);
            if (fd < 0) {
                statusView.setVisibility(View.VISIBLE);
                statusView.setText(getString(R.string.rom_missing, GameInstaller.imageName(image)));
                if (!imageMissingShown) {
                    imageMissingShown = true;
                    showImageMissingDialog(image);
                }
                return;
            }
            GameInstaller.removeUnpackedCopy(this);
            startRequested = true;
            gameStartAt = SystemClock.uptimeMillis();
            applyLowEndDefaultsOnce();
            applyGpuDriver();
            nativeStartGame(GameInstaller.installedRoot(this).getAbsolutePath(), getFilesDir().getAbsolutePath(),
                fd, GameInstaller.decryptedElf(this).getAbsolutePath());
            maybeWarnRemovableStorage(image);
            return;
        }
        File gameRoot = findGameRoot();
        if (gameRoot == null) {
            statusView.setVisibility(View.VISIBLE);
            statusView.setText(getString(R.string.game_not_found, BuildConfig.GAME_FOLDER));
            if (!gamePromptShown) {
                gamePromptShown = true;
                showSelectGameDialog(true);
            }
            return;
        }
        startRequested = true;
        gameStartAt = SystemClock.uptimeMillis();
        applyLowEndDefaultsOnce(); // before the native side reads the INI
        applyGpuDriver();          // before the renderer starts
        nativeStartGame(gameRoot.getAbsolutePath(), getFilesDir().getAbsolutePath(), -1, null);
    }

    /** The image is gone: a removed card, a moved or deleted file. */
    private void showImageMissingDialog(Uri image) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.rom_missing_title)
            .setMessage(getString(R.string.rom_missing_message, GameInstaller.imageName(image)))
            .setPositiveButton(R.string.rom_choose, (d, w) -> pickGameImage())
            .setNeutralButton(R.string.rom_retry, (d, w) -> {
                imageMissingShown = false;
                maybeStartGame();
            })
            .setNegativeButton(R.string.close, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    /**
     * Once per image: reading the game from an SD card works, but a card
     * answers a cold read in 6-12 ms (measured on the Retroid Pocket 5) where
     * internal storage takes well under one, and the game thread waits for it,
     * so a frame is now and then late when a new area streams in.
     */
    private void maybeWarnRemovableStorage(Uri image) {
        if (!GameInstaller.onRemovableStorage(image)) return;
        android.content.SharedPreferences prefs = getSharedPreferences("game", Context.MODE_PRIVATE);
        if (image.toString().equals(prefs.getString("sd_warning_shown_for", null))) return;
        prefs.edit().putString("sd_warning_shown_for", image.toString()).apply();
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.sd_warning_title)
            .setMessage(R.string.sd_warning_message)
            .setPositiveButton(android.R.string.ok, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    // --- Physical controllers --------------------------------------------------------------

    private void pushInput() {
        int buttons = touchButtons | padButtons | padHatButtons | keyboardButtons | mouseButtons;
        int ax = touchAnalogX, ay = touchAnalogY;
        float magnitude = (float) Math.sqrt(padStickX * padStickX + padStickY * padStickY);
        if (keyW || keyA || keyS || keyD) {
            // WASD drives the analog stick, as on the desktop; Alt walks.
            float kx = (keyD ? 1f : 0f) - (keyA ? 1f : 0f);
            float ky = (keyS ? 1f : 0f) - (keyW ? 1f : 0f);
            float reach = keyWalk ? 60f : 127f;
            float length = (float) Math.sqrt(kx * kx + ky * ky);
            if (length > 0f) {
                ax = Math.round(128f + kx / length * reach);
                ay = Math.round(128f + ky / length * reach);
            }
        } else if (magnitude > PAD_DEAD_ZONE) {
            // Rescale past the dead zone so the edge of it reads as zero, not a jump.
            float scaled = Math.min(1f, (magnitude - PAD_DEAD_ZONE) / (1f - PAD_DEAD_ZONE));
            ax = Math.round(128f + padStickX / magnitude * scaled * 127f);
            ay = Math.round(128f + padStickY / magnitude * scaled * 127f);
        }
        ax = Math.max(0, Math.min(255, ax));
        ay = Math.max(0, Math.min(255, ay));
        nativeSetInput(buttons, ax, ay,
            (buttons & TouchControlsView.PSP_CROSS) != 0, (buttons & TouchControlsView.PSP_SQUARE) != 0);
    }

    private static boolean isController(InputDevice device, int source) {
        int sources = device != null ? device.getSources() : source;
        return (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
               (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    /** Keyboard bindings from the desktop host (kKeyBindings in display_window.cpp). */
    private static int keyboardMask(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_SPACE: return TouchControlsView.PSP_CROSS;       // sprint / handbrake
            case KeyEvent.KEYCODE_SHIFT_LEFT:
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return TouchControlsView.PSP_SQUARE; // jump / brake
            case KeyEvent.KEYCODE_F:
            case KeyEvent.KEYCODE_ENTER: return TouchControlsView.PSP_TRIANGLE;    // enter / exit vehicle
            case KeyEvent.KEYCODE_Q: return TouchControlsView.PSP_LEFT;            // previous weapon / station
            case KeyEvent.KEYCODE_E: return TouchControlsView.PSP_RIGHT;           // next weapon / station
            case KeyEvent.KEYCODE_H: return TouchControlsView.PSP_L;               // horn
            case KeyEvent.KEYCODE_DPAD_UP: return TouchControlsView.PSP_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return TouchControlsView.PSP_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return TouchControlsView.PSP_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return TouchControlsView.PSP_RIGHT;
            case KeyEvent.KEYCODE_ESCAPE: return TouchControlsView.PSP_START;      // pause
            case KeyEvent.KEYCODE_TAB: return TouchControlsView.PSP_SELECT;
            default: return 0;
        }
    }

    private boolean handleKeyboard(KeyEvent event) {
        boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
        if (event.getAction() != KeyEvent.ACTION_DOWN && event.getAction() != KeyEvent.ACTION_UP) return false;
        switch (event.getKeyCode()) {
            case KeyEvent.KEYCODE_W: keyW = down; break;
            case KeyEvent.KEYCODE_A: keyA = down; break;
            case KeyEvent.KEYCODE_S: keyS = down; break;
            case KeyEvent.KEYCODE_D: keyD = down; break;
            case KeyEvent.KEYCODE_ALT_LEFT:
            case KeyEvent.KEYCODE_ALT_RIGHT: keyWalk = down; break;
            default: {
                int mask = keyboardMask(event.getKeyCode());
                if (mask == 0) return false;
                if (down) keyboardButtons |= mask; else keyboardButtons &= ~mask;
            }
        }
        if (down) controls.hideForController();
        pushInput();
        return true;
    }

    private static boolean isHardwareKeyboard(KeyEvent event) {
        InputDevice device = event.getDevice();
        return device != null && !device.isVirtual() &&
               (event.getSource() & InputDevice.SOURCE_KEYBOARD) == InputDevice.SOURCE_KEYBOARD &&
               device.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (controls.isEditing()) return super.dispatchKeyEvent(event);
        if (!isController(event.getDevice(), event.getSource()) && isHardwareKeyboard(event) &&
            handleKeyboard(event)) return true;
        // Controller buttons, through the player's mapping (ControllerMapping).
        int action = mapping.action(event.getKeyCode());
        if (action == ControllerMapping.ACTION_MENU && isController(event.getDevice(), event.getSource())) {
            if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) showSettingsDialog();
            return true;
        }
        int mask = action;
        if (mask != 0 && isController(event.getDevice(), event.getSource()) && !controls.isEditing()) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                padButtons |= mask;
                controls.hideForController();
            } else if (event.getAction() == KeyEvent.ACTION_UP) {
                padButtons &= ~mask;
            }
            pushInput();
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    /**
     * Right stick to camera. Most pads report it as Z/RZ, some as RX/RY; the
     * larger deflection of the two pairs wins. Up is positive for the game.
     */
    private void updateCameraStick(MotionEvent event) {
        float x = event.getAxisValue(MotionEvent.AXIS_Z), y = event.getAxisValue(MotionEvent.AXIS_RZ);
        float rx = event.getAxisValue(MotionEvent.AXIS_RX), ry = event.getAxisValue(MotionEvent.AXIS_RY);
        if (rx * rx + ry * ry > x * x + y * y) { x = rx; y = ry; }
        float magnitude = (float) Math.sqrt(x * x + y * y);
        int cx = 0, cy = 0;
        if (magnitude > PAD_DEAD_ZONE) {
            float scaled = Math.min(1f, (magnitude - PAD_DEAD_ZONE) / (1f - PAD_DEAD_ZONE));
            cx = stickCameraValue(x / magnitude * scaled);
            cy = stickCameraValue(-y / magnitude * scaled);
            controls.hideForController();
        }
        padCameraX = cx;
        padCameraY = cy;
        pushCamera();
    }

    /**
     * A stick deflection (-1..1) to the camera axis. Higher sensitivity reaches
     * full turning speed with less of the stick's travel.
     */
    private int stickCameraValue(float deflection) {
        float gain = 0.8f + 0.3f * cameraSensitivity; // 0.8 .. 2.0
        return Math.max(-127, Math.min(127, Math.round(deflection * gain * 127f)));
    }

    private void pushCamera() {
        boolean touchWins = touchCameraX * touchCameraX + touchCameraY * touchCameraY >=
            padCameraX * padCameraX + padCameraY * padCameraY;
        int x = touchWins ? touchCameraX : padCameraX;
        int y = touchWins ? touchCameraY : padCameraY;
        if (x == sentCameraX && y == sentCameraY) return;
        sentCameraX = x;
        sentCameraY = y;
        nativeSetCameraStick(x, y);
    }

    /** Mouse buttons follow the desktop host: fire left, aim right, look behind middle. */
    private boolean handleMouse(MotionEvent event) {
        int state = event.getButtonState();
        int buttons = 0;
        if ((state & MotionEvent.BUTTON_PRIMARY) != 0) buttons |= TouchControlsView.PSP_CIRCLE;
        if ((state & MotionEvent.BUTTON_SECONDARY) != 0) buttons |= TouchControlsView.PSP_R;
        if ((state & MotionEvent.BUTTON_TERTIARY) != 0) buttons |= TouchControlsView.PSP_L;
        if (buttons != 0) {
            controls.hideForController();
            if (!surfaceView.hasPointerCapture()) {
                surfaceView.requestFocus();
                surfaceView.requestPointerCapture();
            }
        }
        if (buttons != mouseButtons) {
            mouseButtons = buttons;
            pushInput();
        }
        return true;
    }

    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        // A mouse click arrives as a touch; keep it away from the on-screen pad.
        if (event.getPointerCount() > 0 && event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE &&
            !controls.isEditing())
            return handleMouse(event);
        return super.dispatchTouchEvent(event);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE &&
            !controls.isEditing()) {
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE)
                return handleMouse(event);
        }
        if (isController(event.getDevice(), event.getSource()) &&
            event.getActionMasked() == MotionEvent.ACTION_MOVE && !controls.isEditing()) {
            padStickX = event.getAxisValue(MotionEvent.AXIS_X);
            padStickY = event.getAxisValue(MotionEvent.AXIS_Y);
            updateCameraStick(event);
            // Many pads report the D-pad as a hat axis rather than as keys.
            float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
            // They and analog triggers count as their keys, so the mapping applies.
            int hat = 0;
            if (hatX < -0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_DPAD_LEFT);
            if (hatX > 0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_DPAD_RIGHT);
            if (hatY < -0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_DPAD_UP);
            if (hatY > 0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_DPAD_DOWN);
            // Analog triggers on pads that send no L2/R2 key events.
            if (event.getAxisValue(MotionEvent.AXIS_LTRIGGER) > 0.5f ||
                event.getAxisValue(MotionEvent.AXIS_BRAKE) > 0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_BUTTON_L2);
            if (event.getAxisValue(MotionEvent.AXIS_RTRIGGER) > 0.5f ||
                event.getAxisValue(MotionEvent.AXIS_GAS) > 0.5f) hat |= mapping.pspMask(KeyEvent.KEYCODE_BUTTON_R2);
            padHatButtons = hat;
            if (hat != 0 || Math.abs(padStickX) > PAD_DEAD_ZONE || Math.abs(padStickY) > PAD_DEAD_ZONE)
                controls.hideForController();
            pushInput();
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    // --- Resolution ------------------------------------------------------------------------

    /** One choice in the resolution dialog: its label and the [Rendering] keys it writes. */
    private static final class ResolutionChoice {
        final String label, mode;
        final int scale;
        ResolutionChoice(String label, String mode, int scale) {
            this.label = label; this.mode = mode; this.scale = scale;
        }
    }

    /** Width the renderer actually uses at this height: widescreen fills the panel's shape. */
    private int widescreenWidth(int height) {
        return panelHeight > 0 ? Math.round(height * (float) panelWidth / panelHeight) : height * 480 / 272;
    }

    private List<ResolutionChoice> resolutionChoices() {
        List<ResolutionChoice> choices = new ArrayList<>();
        // The PSP's own 272 lines, widened to the panel: for low-end phones.
        choices.add(new ResolutionChoice(
            getString(R.string.resolution_psp, widescreenWidth(272)), "Scale", 1));
        // Below HD: twice the PSP's own height, for the smoothest frame rate.
        choices.add(new ResolutionChoice(
            getString(R.string.resolution_performance, widescreenWidth(544)), "Scale", 2));
        choices.add(new ResolutionChoice(getString(R.string.resolution_hd, widescreenWidth(816)),
            "Scale", 3));
        choices.add(new ResolutionChoice(getString(R.string.resolution_full_hd, widescreenWidth(1088)),
            "Scale", 4));
        choices.add(new ResolutionChoice(
            getString(R.string.resolution_native, panelWidth, panelHeight), "Desktop", 0));
        return choices;
    }

    private AlertDialog settingsDialog;

    /** The menu: Back, the ⚙ button or a controller button mapped to it. The game waits while it is open. */
    private void showSettingsDialog() {
        if (settingsDialog != null && settingsDialog.isShowing()) return;
        controls.releaseAll();
        List<String> labels = new ArrayList<>();
        List<Runnable> actions = new ArrayList<>();
        boolean running = startRequested;
        if (running) {
            labels.add(getString(R.string.menu_resume)); actions.add(() -> { });
            labels.add(getString(R.string.menu_save_states)); actions.add(this::showSaveStateDialog);
        }
        labels.add(getString(R.string.menu_graphics)); actions.add(this::showGraphicsDialog);
        labels.add(getString(R.string.menu_resolution)); actions.add(this::showResolutionDialog);
        labels.add(getString(R.string.menu_fps)); actions.add(this::showFrameRateDialog);
        labels.add(getString(R.string.menu_controller)); actions.add(() -> mapping.showDialog(this, this::hideSystemBars));
        labels.add(getString(R.string.menu_camera)); actions.add(this::showCameraSensitivityDialog);
        labels.add(getString(R.string.menu_gpu_driver)); actions.add(this::showGpuDriverDialog);
        labels.add(getString(R.string.menu_import_saves)); actions.add(this::showImportSavesDialog);
        labels.add(getString(R.string.menu_game_image)); actions.add(() -> showSelectGameDialog(false));
        labels.add(getString(R.string.menu_touch_controls)); actions.add(this::showTouchModeDialog);
        labels.add(getString(R.string.menu_edit_controls)); actions.add(() -> controls.setEditMode(true));
        labels.add(getString(R.string.menu_reset_controls)); actions.add(controls::resetLayout);
        settingsDialog = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.settings_title)
            .setItems(labels.toArray(new String[0]), (dialog, which) -> actions.get(which).run())
            .setNegativeButton(R.string.close, null)
            .setNeutralButton(R.string.menu_quit, (d, w) -> confirmQuit())
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    /** Touch controls on screen: hidden while a controller is used, always, or never. */
    private void showTouchModeDialog() {
        android.content.SharedPreferences prefs = getSharedPreferences("controls", Context.MODE_PRIVATE);
        int current = prefs.getInt("touch_mode", TouchControlsView.MODE_AUTO);
        String[] labels = {getString(R.string.touch_auto), getString(R.string.touch_always),
            getString(R.string.touch_off)};
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.touch_title)
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                prefs.edit().putInt("touch_mode", which).apply();
                controls.setMode(which);
                dialog.dismiss();
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void confirmQuit() {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.quit_title)
            .setMessage(R.string.quit_message)
            .setPositiveButton(R.string.menu_quit, (d, w) -> {
                clearGpuDriverGuard();
                finishAndRemoveTask();
                // The game thread cannot be restarted in this process.
                handler.postDelayed(() -> Runtime.getRuntime().exit(0), 300);
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    // --- Game image ------------------------------------------------------------------------

    /**
     * Asks for the user's own disc image. On first start it also offers the
     * shared-storage folder older versions read the game from.
     */
    private void showSelectGameDialog(boolean firstStart) {
        AlertDialog.Builder builder = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(firstStart ? R.string.rom_title_first : R.string.rom_title)
            .setMessage(getString(firstStart ? R.string.rom_message_first : R.string.rom_message,
                BuildConfig.GAME_ID, BuildConfig.GAME_FOLDER))
            .setPositiveButton(R.string.rom_choose, (d, w) -> pickGameImage())
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars());
        if (firstStart && !hasFileAccess())
            builder.setNeutralButton(R.string.rom_use_folder, (d, w) -> requestFileAccess());
        builder.show();
    }

    private void requestFileAccess() {
        if (permissionPrompted && hasFileAccess()) return;
        permissionPrompted = true;
        statusView.setText(getString(R.string.permission_needed, BuildConfig.GAME_FOLDER));
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:" + getPackageName())));
        } catch (Exception ignored) {
            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    private void pickGameImage() {
        Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*")
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        try {
            startActivityForResult(pick, REQUEST_GAME_IMAGE);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, getString(R.string.rom_failed, e.getMessage()), Toast.LENGTH_LONG).show();
        }
    }

    /**
     * Checks the chosen image and decrypts its executable (GameInstaller);
     * nothing is copied, the game reads the image itself.
     */
    private void installGameImage(Uri image) {
        installing = true;
        final boolean restartAfter = startRequested; // the running game reads the old one
        float dp = getResources().getDisplayMetrics().density;
        AlertDialog.Builder progressBuilder =
            new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert);
        Context themed = progressBuilder.getContext();  // dialog colours for its text
        LinearLayout content = new LinearLayout(themed);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(Math.round(24 * dp), Math.round(8 * dp), Math.round(24 * dp), Math.round(16 * dp));
        android.widget.ProgressBar bar = new android.widget.ProgressBar(themed, null,
            android.R.attr.progressBarStyleHorizontal);
        bar.setIndeterminate(true);
        TextView label = new TextView(themed);
        label.setTextAppearance(android.R.style.TextAppearance_DeviceDefault_Medium);
        label.setText(R.string.rom_checking);
        content.addView(bar);
        content.addView(label);
        AlertDialog progress = progressBuilder
            .setTitle(R.string.rom_installing)
            .setView(content)
            .setCancelable(false)
            .show();
        new Thread(() -> {
            String failure = null;
            try {
                new GameInstaller(this, BuildConfig.GAME_ID, BuildConfig.ELF_SHA256).select(image);
            } catch (GameInstaller.InstallException e) {
                failure = e.getMessage();
            } catch (IOException | RuntimeException e) {
                failure = e.getMessage() != null ? e.getMessage() : e.toString();
            }
            final String error = failure;
            runOnUiThread(() -> {
                progress.dismiss();
                installing = false;
                if (error != null) {
                    new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                        .setTitle(R.string.rom_failed_title)
                        .setMessage(error)
                        .setPositiveButton(R.string.rom_choose, (d, w) -> pickGameImage())
                        .setNegativeButton(R.string.close, null)
                        .setOnDismissListener(d -> hideSystemBars())
                        .show();
                    return;
                }
                if (restartAfter) {
                    Toast.makeText(this, R.string.rom_installed_restart, Toast.LENGTH_LONG).show();
                    handler.postDelayed(this::restartApp, 1500);
                    return;
                }
                Toast.makeText(this, R.string.rom_installed, Toast.LENGTH_SHORT).show();
                imageMissingShown = false;
                maybeStartGame();
                offerPpssppSaveImport();
            });
        }, "VCSGameImage").start();
    }

    // --- Saves from PPSSPP -----------------------------------------------------------------

    private static final String[] PPSSPP_PACKAGES = {"org.ppsspp.ppssppgold", "org.ppsspp.ppsspp"};

    /** The installed PPSSPP's package, or null. */
    private String installedPpsspp() {
        for (String name : PPSSPP_PACKAGES) {
            try {
                getPackageManager().getPackageInfo(name, 0);
                return name;
            } catch (android.content.pm.PackageManager.NameNotFoundException ignored) {
            }
        }
        return null;
    }

    /** After the first install: the player's PPSSPP saves are one tap away. */
    private void offerPpssppSaveImport() {
        if (installedPpsspp() == null || new File(SaveImporter.saveRoot(this), BuildConfig.GAME_ID + "S0").exists())
            return;
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.import_ppsspp_title)
            .setMessage(getString(R.string.import_ppsspp_offer, BuildConfig.GAME_ID))
            .setPositiveButton(R.string.import_ppsspp_button, (d, w) -> pickPpssppSaves())
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    /**
     * Opens the system folder picker on PPSSPP's SAVEDATA folder. Android 11+
     * hides other apps' data folders from file access, but the picker can still
     * grant one of them on many devices; where it cannot, the player picks a
     * copy of the folder instead.
     */
    private void pickPpssppSaves() {
        String ppsspp = installedPpsspp();
        String path = ppsspp != null ? "Android/data/" + ppsspp + "/files/PSP/SAVEDATA" : "PSP/SAVEDATA";
        Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        if (Build.VERSION.SDK_INT >= 26) {
            pick.putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI,
                android.provider.DocumentsContract.buildDocumentUri(
                    "com.android.externalstorage.documents", "primary:" + path));
        }
        try {
            startActivityForResult(pick, REQUEST_IMPORT_SAVES);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, getString(R.string.import_saves_failed, e.getMessage()), Toast.LENGTH_LONG).show();
        }
    }

    // --- Graphics --------------------------------------------------------------------------

    /** One [Rendering] option of the graphics dialog: its INI key, choices and default. */
    private static final class GraphicsOption {
        final int title;
        final String key;
        final String[] values;
        final int[] labels;
        final String fallback;
        GraphicsOption(int title, String key, String[] values, int[] labels, String fallback) {
            this.title = title; this.key = key; this.values = values; this.labels = labels; this.fallback = fallback;
        }
    }

    private static final GraphicsOption[] GRAPHICS_OPTIONS = {
        new GraphicsOption(R.string.gfx_texture_filter, "TextureFilter",
            new String[]{"Auto", "Linear", "Nearest"},
            new int[]{R.string.gfx_filter_auto, R.string.gfx_filter_linear, R.string.gfx_filter_nearest}, "Auto"),
        new GraphicsOption(R.string.gfx_mipmaps, "Mipmaps",
            new String[]{"true", "false"},
            new int[]{R.string.gfx_on, R.string.gfx_off}, "true"),
        new GraphicsOption(R.string.gfx_anisotropic, "AnisotropicFiltering",
            new String[]{"1", "2", "4", "8", "16"},
            new int[]{R.string.gfx_off, R.string.gfx_2x, R.string.gfx_4x, R.string.gfx_8x, R.string.gfx_16x}, "1"),
        new GraphicsOption(R.string.gfx_msaa, "MSAA",
            new String[]{"1", "2", "4"},
            new int[]{R.string.gfx_off, R.string.gfx_2x, R.string.gfx_4x}, "1"),
        new GraphicsOption(R.string.gfx_fxaa, "FXAA",
            new String[]{"false", "true"},
            new int[]{R.string.gfx_off, R.string.gfx_on}, "false"),
        new GraphicsOption(R.string.gfx_upscaler, "Upscaler",
            new String[]{"Bilinear", "FSR"},
            new int[]{R.string.gfx_upscaler_bilinear, R.string.gfx_upscaler_fsr}, "Bilinear"),
        new GraphicsOption(R.string.gfx_sharpening, "Sharpening",
            new String[]{"0", "35", "65", "100"},
            new int[]{R.string.gfx_off, R.string.gfx_low, R.string.gfx_medium, R.string.gfx_high}, "0"),
    };

    private int graphicsChoice(GraphicsOption option) {
        String value = readConfigValue("Rendering", option.key.toLowerCase(Locale.ROOT));
        if (value == null) value = option.fallback;
        for (int i = 0; i < option.values.length; ++i)
            if (option.values[i].equalsIgnoreCase(value)) return i;
        for (int i = 0; i < option.values.length; ++i)
            if (option.values[i].equalsIgnoreCase(option.fallback)) return i;
        return 0;
    }

    /**
     * Image options after PPSSPP's: texture filtering, anisotropic filtering,
     * MSAA, FXAA, FSR 1 upscaling and contrast-adaptive sharpening. They apply
     * when the game restarts.
     */
    private void showGraphicsDialog() {
        controls.releaseAll();
        String[] items = new String[GRAPHICS_OPTIONS.length];
        for (int i = 0; i < items.length; ++i) {
            GraphicsOption option = GRAPHICS_OPTIONS[i];
            items[i] = getString(option.title) + "  —  " + getString(option.labels[graphicsChoice(option)]);
        }
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.gfx_title)
            .setItems(items, (dialog, which) -> showGraphicsOptionDialog(GRAPHICS_OPTIONS[which]))
            .setNegativeButton(R.string.close, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void showGraphicsOptionDialog(GraphicsOption option) {
        String[] labels = new String[option.labels.length];
        for (int i = 0; i < labels.length; ++i) labels[i] = getString(option.labels[i]);
        int current = graphicsChoice(option);
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(option.title)
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                dialog.dismiss();
                if (which == current) {
                    showGraphicsDialog();
                    return;
                }
                if (!writeConfigKeys("Rendering", new String[]{option.key}, new String[]{option.values[which]})) {
                    Toast.makeText(this, R.string.gfx_save_failed, Toast.LENGTH_SHORT).show();
                    return;
                }
                // Applied by the renderer between two frames (once the menu
                // closes and the game runs again): no restart.
                if (startRequested) {
                    nativeApplyGraphicsSettings();
                    Toast.makeText(this, R.string.gfx_applies_live, Toast.LENGTH_SHORT).show();
                }
                showGraphicsDialog();
            })
            .setNegativeButton(R.string.cancel, (d, w) -> showGraphicsDialog())
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    /**
     * The game's frame rate. VCS itself draws 30 frames a second on the PSP;
     * 60 doubles every frame's work, which a low-end phone cannot keep up with.
     */
    private void showFrameRateDialog() {
        controls.releaseAll();
        String[] labels = {getString(R.string.fps_30), getString(R.string.fps_60)};
        int current = readConfigInt("Timing", "framerate", 60) <= 30 ? 0 : 1;
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.fps_title)
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                dialog.dismiss();
                if (which == current) return;
                if (!writeConfigKeys("Timing", new String[]{"FrameRate"},
                        new String[]{which == 0 ? "30" : "60"}, "fps", "targetfps")) {
                    statusView.setVisibility(View.VISIBLE);
                    statusView.setText(R.string.fps_save_failed);
                    return;
                }
                confirmRestart();
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    /**
     * First launch on a slow phone starts at the PSP's own resolution and frame
     * rate, so a tester with a Helio G85 does not meet the game at its heaviest.
     * Settings the player already chose are left alone.
     */
    private void applyLowEndDefaultsOnce() {
        android.content.SharedPreferences prefs = getSharedPreferences("controls", Context.MODE_PRIVATE);
        if (prefs.getBoolean("low_end_checked", false)) return;
        prefs.edit().putBoolean("low_end_checked", true).apply();
        long fastestKhz = 0;
        for (int cpu = 0; cpu < 32; ++cpu) {
            File file = new File("/sys/devices/system/cpu/cpu" + cpu + "/cpufreq/cpuinfo_max_freq");
            if (!file.isFile()) continue;
            try {
                fastestKhz = Math.max(fastestKhz,
                    Long.parseLong(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).trim()));
            } catch (IOException | NumberFormatException ignored) {
            }
        }
        android.app.ActivityManager activity = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        android.app.ActivityManager.MemoryInfo memory = new android.app.ActivityManager.MemoryInfo();
        if (activity != null) activity.getMemoryInfo(memory);
        // Below ~2.6 GHz peak (Helio G-series, Snapdragon 6xx/7xx) or under 4 GB.
        boolean lowEnd = (fastestKhz > 0 && fastestKhz < 2_600_000L) ||
            (activity != null && activity.isLowRamDevice()) ||
            (memory.totalMem > 0 && memory.totalMem < 4L * 1024 * 1024 * 1024);
        if (!lowEnd) return;
        if (readConfigValue("Rendering", "internalscale") == null &&
            readConfigValue("Rendering", "internalresolutionmode") == null)
            writeResolution(new ResolutionChoice("", "Scale", 1));
        if (readConfigValue("Timing", "framerate") == null)
            writeConfigKeys("Timing", new String[]{"FrameRate"}, new String[]{"30"}, "fps", "targetfps");
    }

    /** How far the camera turns per finger drag. Takes effect at once. */
    private void showCameraSensitivityDialog() {
        controls.releaseAll();
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.camera_sensitivity_title)
            .setSingleChoiceItems(getResources().getStringArray(R.array.camera_sensitivity_labels), cameraSensitivity, (dialog, which) -> {
                cameraSensitivity = which;
                getSharedPreferences("controls", Context.MODE_PRIVATE).edit()
                    .putInt("camera_sensitivity", which).apply();
                dialog.dismiss();
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    // --- GPU driver ------------------------------------------------------------------------

    /**
     * Marks a start on a custom driver until the game has run on it for a few
     * seconds. A driver that crashes the app while starting would otherwise
     * crash it on every launch, before the settings button can be reached.
     */
    private File gpuDriverGuard() {
        return new File(getFilesDir(), "gpu_driver_starting");
    }

    private void clearGpuDriverGuard() {
        File guard = gpuDriverGuard();
        if (guard.exists()) //noinspection ResultOfMethodCallIgnored
            guard.delete();
    }

    /** Hands the chosen driver package to the renderer; the system driver when none is chosen. */
    private void applyGpuDriver() {
        GpuDrivers.Driver driver = gpuDrivers.selected();
        File guard = gpuDriverGuard();
        if (guard.exists()) {
            // The last start on a custom driver never got going: that driver
            // crashed it. Back to the system driver, and say why.
            clearGpuDriverGuard();
            if (driver != null) {
                gpuDrivers.select(null);
                Toast.makeText(this, getString(R.string.gpu_driver_crashed, driver.name),
                    Toast.LENGTH_LONG).show();
                driver = null;
            }
        }
        if (driver != null) {
            try {
                Files.write(guard.toPath(), driver.folder.getName().getBytes(StandardCharsets.UTF_8));
            } catch (IOException ignored) {
            }
        }
        String hookDir = getApplicationInfo().nativeLibraryDir + "/";
        if (driver == null) nativeSetGpuDriver("", "", hookDir);
        else nativeSetGpuDriver(driver.folder.getAbsolutePath() + "/", driver.libraryName, hookDir);
    }

    /** System driver or an installed package (Turnip and the like). Applies at the next start. */
    private void showGpuDriverDialog() {
        controls.releaseAll();
        List<GpuDrivers.Driver> drivers = gpuDrivers.installed();
        GpuDrivers.Driver selected = gpuDrivers.selected();
        String[] labels = new String[drivers.size() + 1];
        labels[0] = getString(R.string.gpu_driver_system);
        int chosen = 0;
        for (int i = 0; i < drivers.size(); ++i) {
            labels[i + 1] = drivers.get(i).label();
            if (selected != null && selected.folder.equals(drivers.get(i).folder)) chosen = i + 1;
        }
        final int current = chosen;
        AlertDialog.Builder builder = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert);
        builder.setCustomTitle(gpuDriverTitle(builder.getContext()))
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                dialog.dismiss();
                if (which == current) return;
                gpuDrivers.select(which == 0 ? null : drivers.get(which - 1));
                confirmRestart();
            })
            .setPositiveButton(R.string.gpu_driver_install, (d, w) -> pickGpuDriverPackage())
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars());
        if (!drivers.isEmpty())
            builder.setNeutralButton(R.string.gpu_driver_remove, (d, w) -> showRemoveGpuDriverDialog(drivers));
        builder.show();
    }

    /** "GPU driver", with the GPU and Vulkan version the renderer runs on now. */
    private View gpuDriverTitle(Context context) {
        float dp = getResources().getDisplayMetrics().density;
        LinearLayout title = new LinearLayout(context);
        title.setOrientation(LinearLayout.VERTICAL);
        title.setPadding(Math.round(24 * dp), Math.round(20 * dp), Math.round(24 * dp), Math.round(4 * dp));
        TextView heading = new TextView(context);
        heading.setTextAppearance(android.R.style.TextAppearance_DeviceDefault_DialogWindowTitle);
        heading.setText(R.string.gpu_driver_title);
        title.addView(heading);
        String summary = nativeGpuDeviceSummary();
        if (!summary.isEmpty()) {
            TextView running = new TextView(context);
            running.setTextAppearance(android.R.style.TextAppearance_DeviceDefault_Small);
            running.setText(getString(R.string.gpu_driver_running, summary));
            title.addView(running);
        }
        return title;
    }

    private void showRemoveGpuDriverDialog(List<GpuDrivers.Driver> drivers) {
        String[] labels = new String[drivers.size()];
        for (int i = 0; i < labels.length; ++i) labels[i] = drivers.get(i).label();
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.gpu_driver_remove_title)
            .setItems(labels, (dialog, which) -> {
                GpuDrivers.Driver driver = drivers.get(which);
                GpuDrivers.Driver selected = gpuDrivers.selected();
                boolean wasSelected = selected != null && selected.folder.equals(driver.folder);
                gpuDrivers.remove(driver);
                Toast.makeText(this, getString(R.string.gpu_driver_removed, driver.label()),
                    Toast.LENGTH_SHORT).show();
                if (wasSelected) confirmRestart();
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void pickGpuDriverPackage() {
        Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*")
            .putExtra(Intent.EXTRA_MIME_TYPES, new String[]{
                "application/zip", "application/x-zip-compressed", "application/octet-stream"});
        try {
            startActivityForResult(pick, REQUEST_GPU_DRIVER);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, getString(R.string.gpu_driver_install_failed, e.getMessage()),
                Toast.LENGTH_LONG).show();
        }
    }

    /** The game's own saves from a PSP or PPSSPP (see SaveImporter). */
    private void showImportSavesDialog() {
        controls.releaseAll();
        boolean ppsspp = installedPpsspp() != null;
        AlertDialog.Builder builder = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.import_saves_title)
            .setMessage(getString(ppsspp ? R.string.import_saves_message_ppsspp : R.string.import_saves_message,
                BuildConfig.GAME_ID))
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars());
        if (ppsspp) {
            builder.setPositiveButton(R.string.import_ppsspp_button, (d, w) -> pickPpssppSaves());
            builder.setNeutralButton(R.string.import_saves_choose, (d, w) -> pickSaveFolder());
        } else {
            builder.setPositiveButton(R.string.import_saves_choose, (d, w) -> pickSaveFolder());
        }
        builder.show();
    }

    private void pickSaveFolder() {
        try {
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQUEST_IMPORT_SAVES);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, getString(R.string.import_saves_failed, e.getMessage()), Toast.LENGTH_LONG).show();
        }
    }

    private void importSaves(Uri tree) {
        Toast.makeText(this, R.string.import_saves_working, Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String message;
            try {
                SaveImporter.Result result =
                    new SaveImporter(this, BuildConfig.GAME_ID, BuildConfig.SAVE_KEY).importTree(tree);
                StringBuilder text = new StringBuilder();
                if (!result.imported.isEmpty())
                    text.append(getString(R.string.import_saves_done, String.join(", ", result.imported)));
                if (!result.failed.isEmpty()) {
                    if (text.length() > 0) text.append('\n');
                    text.append(getString(R.string.import_saves_failed, String.join("; ", result.failed)));
                }
                if (text.length() == 0) text.append(getString(R.string.import_saves_none, BuildConfig.GAME_ID));
                message = text.toString();
            } catch (IOException | RuntimeException e) {
                message = getString(R.string.import_saves_failed,
                    e.getMessage() != null ? e.getMessage() : e.toString());
            }
            final String shown = message;
            runOnUiThread(() -> Toast.makeText(this, shown, Toast.LENGTH_LONG).show());
        }, "VCSSaveImport").start();
    }

    @Override protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQUEST_GAME_IMAGE) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) installGameImage(data.getData());
            else if (!startRequested) statusView.setVisibility(View.VISIBLE);
            return;
        }
        if (requestCode == REQUEST_IMPORT_SAVES) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) importSaves(data.getData());
            return;
        }
        if (requestCode != REQUEST_GPU_DRIVER || resultCode != RESULT_OK || data == null || data.getData() == null)
            return;
        Uri uri = data.getData();
        Toast.makeText(this, R.string.gpu_driver_installing, Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            GpuDrivers.Driver installed = null;
            String failure = null;
            try {
                installed = gpuDrivers.install(uri);
            } catch (IOException | RuntimeException e) {
                failure = e.getMessage() != null ? e.getMessage() : e.toString();
            }
            final GpuDrivers.Driver driver = installed;
            final String error = failure;
            runOnUiThread(() -> {
                if (driver == null) {
                    Toast.makeText(this, getString(R.string.gpu_driver_install_failed, error),
                        Toast.LENGTH_LONG).show();
                    return;
                }
                // Installing a driver is asking to use it.
                gpuDrivers.select(driver);
                Toast.makeText(this, getString(R.string.gpu_driver_installed, driver.label()),
                    Toast.LENGTH_SHORT).show();
                confirmRestart();
            });
        }, "VCSGpuDriverInstall").start();
    }

    private File stateFile(int slot) {
        return new File(new File(getFilesDir(), "savestates"), "slot" + slot + ".vcss");
    }

    /** Save states: the whole game at this instant, apart from the game's own saves. */
    private void showSaveStateDialog() {
        controls.releaseAll();
        if (stateBusy) return;
        DateFormat format = DateFormat.getDateTimeInstance(DateFormat.SHORT, DateFormat.SHORT);
        String[] items = new String[STATE_SLOTS];
        for (int i = 0; i < STATE_SLOTS; ++i) {
            File file = stateFile(i + 1);
            items[i] = getString(R.string.slot_entry, i + 1, file.isFile()
                ? format.format(new Date(file.lastModified())) : getString(R.string.slot_empty_short));
        }
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.save_states_title)
            .setItems(items, (dialog, which) -> showStateSlotDialog(which + 1))
            .setNegativeButton(R.string.close, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void showStateSlotDialog(int slot) {
        File file = stateFile(slot);
        AlertDialog.Builder builder = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(getString(R.string.slot_title, slot))
            .setMessage(file.isFile()
                ? R.string.slot_load_warning : R.string.slot_empty)
            .setPositiveButton(file.isFile() ? R.string.slot_overwrite : R.string.slot_save_here,
                (d, w) -> runStateOperation(true, file))
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars());
        if (file.isFile()) builder.setNeutralButton(R.string.slot_load, (d, w) -> runStateOperation(false, file));
        builder.show();
    }

    private void runStateOperation(boolean save, File file) {
        stateBusy = true;
        Toast.makeText(this, save ? R.string.saving_state : R.string.loading_state, Toast.LENGTH_SHORT).show();
        // The native side waits for the game's next frame, so not on the UI thread.
        new Thread(() -> {
            String message = nativeSaveState(save, file.getAbsolutePath());
            runOnUiThread(() -> {
                stateBusy = false;
                Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
            });
        }, "VCSSaveState").start();
    }

    private void showResolutionDialog() {
        controls.releaseAll();
        List<ResolutionChoice> choices = resolutionChoices();
        String[] labels = new String[choices.size()];
        for (int i = 0; i < labels.length; ++i) labels[i] = choices.get(i).label;
        int current = currentResolutionIndex(choices);
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.resolution_title)
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                dialog.dismiss();
                if (which == current) return;
                if (!writeResolution(choices.get(which))) {
                    statusView.setVisibility(View.VISIBLE);
                    statusView.setText(R.string.resolution_save_failed);
                    return;
                }
                confirmRestart();
            })
            .setNegativeButton(R.string.cancel, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void confirmRestart() {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.restart_title)
            .setMessage(R.string.restart_message)
            .setPositiveButton(R.string.restart_now, (d, w) -> restartApp())
            .setNegativeButton(R.string.restart_later, null)
            .setOnDismissListener(d -> hideSystemBars())
            .show();
    }

    private void restartApp() {
        clearGpuDriverGuard(); // a restart asked for, not a crash
        Intent launch = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (launch == null) return;
        Intent restart = Intent.makeRestartActivityTask(launch.getComponent());
        startActivity(restart);
        // The renderer is configured once per process; a fresh one picks up the new size.
        Runtime.getRuntime().exit(0);
    }

    private File configFile() {
        return new File(getFilesDir(), CONFIG_FILE);
    }

    private List<String> readConfig() {
        try {
            File file = configFile();
            if (file.isFile()) return new ArrayList<>(Files.readAllLines(file.toPath(), StandardCharsets.UTF_8));
        } catch (IOException ignored) {
        }
        return new ArrayList<>();
    }

    private static String keyOf(String line) {
        int eq = line.indexOf('=');
        return eq < 0 ? "" : line.substring(0, eq).trim().toLowerCase(Locale.ROOT);
    }

    private static String valueOf(String line) {
        int eq = line.indexOf('=');
        return eq < 0 ? "" : line.substring(eq + 1).trim();
    }

    private int currentResolutionIndex(List<ResolutionChoice> choices) {
        String mode = "scale";
        int scale = 3; // the Android default, see RenderingConfiguration
        boolean inRendering = false;
        for (String raw : readConfig()) {
            String line = raw.trim();
            if (line.startsWith("[")) {
                inRendering = line.equalsIgnoreCase("[Rendering]");
                continue;
            }
            if (!inRendering) continue;
            String key = keyOf(line);
            if (key.equals("internalresolutionmode") || key.equals("internalmode"))
                mode = valueOf(line).toLowerCase(Locale.ROOT);
            else if (key.equals("internalscale") || key.equals("scale")) {
                try { scale = Integer.parseInt(valueOf(line)); } catch (NumberFormatException ignored) { }
            }
        }
        for (int i = 0; i < choices.size(); ++i) {
            ResolutionChoice c = choices.get(i);
            if (c.mode.equalsIgnoreCase("Desktop") &&
                (mode.equals("desktop") || mode.equals("native") || mode.equals("monitor"))) return i;
            if (c.mode.equalsIgnoreCase("Scale") && mode.startsWith("scale") && c.scale == scale) return i;
        }
        return -1;
    }

    /** The value of `key` (lower case) in `[section]`, or null when absent. */
    private String readConfigValue(String section, String key) {
        boolean inSection = false;
        String found = null;
        for (String raw : readConfig()) {
            String line = raw.trim();
            if (line.startsWith("[")) {
                inSection = line.equalsIgnoreCase("[" + section + "]");
                continue;
            }
            if (inSection && keyOf(line).equals(key)) found = valueOf(line);
        }
        return found;
    }

    private int readConfigInt(String section, String key, int fallback) {
        String value = readConfigValue(section, key);
        try {
            return value != null ? Integer.parseInt(value) : fallback;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    /**
     * Sets `keys` to `values` in `[section]`, dropping any earlier spelling of
     * them (and of `aliases`) and keeping everything else in the file.
     */
    private boolean writeConfigKeys(String section, String[] keys, String[] values, String... aliases) {
        List<String> replaced = new ArrayList<>();
        for (String key : keys) replaced.add(key.toLowerCase(Locale.ROOT));
        for (String alias : aliases) replaced.add(alias.toLowerCase(Locale.ROOT));
        List<String> ours = new ArrayList<>();
        for (int i = 0; i < keys.length; ++i) ours.add(keys[i] + "=" + values[i]);
        List<String> out = new ArrayList<>();
        boolean inSection = false, sawSection = false;
        for (String raw : readConfig()) {
            String line = raw.trim();
            if (line.startsWith("[")) {
                inSection = line.equalsIgnoreCase("[" + section + "]");
                out.add(raw);
                if (inSection && !sawSection) {
                    sawSection = true;
                    out.addAll(ours);
                }
                continue;
            }
            if (inSection && replaced.contains(keyOf(line))) continue;
            out.add(raw);
        }
        if (!sawSection) {
            out.add("[" + section + "]");
            if (section.equals("Rendering")) out.add("Backend=Vulkan");
            out.addAll(ours);
        }
        try {
            Files.write(configFile().toPath(), out, StandardCharsets.UTF_8);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /** Rewrites only the resolution keys of [Rendering], keeping everything else in the file. */
    private boolean writeResolution(ResolutionChoice choice) {
        if (choice.scale > 0)
            return writeConfigKeys("Rendering", new String[]{"InternalResolutionMode", "InternalScale"},
                new String[]{choice.mode, String.valueOf(choice.scale)}, "internalmode", "scale");
        return writeConfigKeys("Rendering", new String[]{"InternalResolutionMode"},
            new String[]{choice.mode}, "internalmode", "internalscale", "scale");
    }

    // --- Surface ---------------------------------------------------------------------------

    @Override public void surfaceCreated(SurfaceHolder holder) {
        nativeSetSurface(holder.getSurface());
        surfaceReady = true;
        maybeStartGame();
    }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        nativeSetSurface(holder.getSurface());
    }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        nativeSetSurface(null);
    }
    @Override protected void onDestroy() {
        handler.removeCallbacks(statusPoll);
        nativeStopGame();
        clearGpuDriverGuard(); // closed normally, not a crash
        super.onDestroy();
    }

    /**
     * The game picture, edge to edge. The game renders widescreen (Hor+) at the
     * panel's own aspect - Widescreen is on by default on Android - so filling
     * the screen shows more of the world rather than stretching it.
     */
    private final class GameSurface extends SurfaceView {
        GameSurface() { super(MainActivity.this); }
    }
}
