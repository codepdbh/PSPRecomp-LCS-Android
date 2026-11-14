package com.psprecomp.vcs;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Which physical controller button drives which PSP button, editable from the
 * settings. Analog triggers and a hat-switch D-pad are treated as their
 * L2/R2 and D-pad keys, so they can be remapped like any button.
 */
final class ControllerMapping {
    /** Not a PSP button: opens the app's menu. */
    static final int ACTION_MENU = 1 << 30;

    private static final String PREFS = "controls";
    private static final String KEY = "controller_map";

    /** The bindable actions, in the order the mapping dialog lists them. */
    static final int[] ACTIONS = {
        TouchControlsView.PSP_CROSS, TouchControlsView.PSP_CIRCLE,
        TouchControlsView.PSP_SQUARE, TouchControlsView.PSP_TRIANGLE,
        TouchControlsView.PSP_L, TouchControlsView.PSP_R,
        TouchControlsView.PSP_START, TouchControlsView.PSP_SELECT,
        TouchControlsView.PSP_UP, TouchControlsView.PSP_DOWN,
        TouchControlsView.PSP_LEFT, TouchControlsView.PSP_RIGHT,
        ACTION_MENU,
    };

    private final Context context;
    // keyCode -> action
    private final Map<Integer, Integer> map = new LinkedHashMap<>();

    ControllerMapping(Context context) {
        this.context = context;
        load();
    }

    /** The standard layout: buttons by position, both shoulder pairs as L/R. */
    private static Map<Integer, Integer> defaults() {
        Map<Integer, Integer> m = new LinkedHashMap<>();
        m.put(KeyEvent.KEYCODE_BUTTON_A, TouchControlsView.PSP_CROSS);
        m.put(KeyEvent.KEYCODE_BUTTON_B, TouchControlsView.PSP_CIRCLE);
        m.put(KeyEvent.KEYCODE_BUTTON_X, TouchControlsView.PSP_SQUARE);
        m.put(KeyEvent.KEYCODE_BUTTON_Y, TouchControlsView.PSP_TRIANGLE);
        m.put(KeyEvent.KEYCODE_BUTTON_L1, TouchControlsView.PSP_L);
        m.put(KeyEvent.KEYCODE_BUTTON_L2, TouchControlsView.PSP_L);
        m.put(KeyEvent.KEYCODE_BUTTON_R1, TouchControlsView.PSP_R);
        m.put(KeyEvent.KEYCODE_BUTTON_R2, TouchControlsView.PSP_R);
        m.put(KeyEvent.KEYCODE_BUTTON_START, TouchControlsView.PSP_START);
        m.put(KeyEvent.KEYCODE_BUTTON_SELECT, TouchControlsView.PSP_SELECT);
        m.put(KeyEvent.KEYCODE_DPAD_UP, TouchControlsView.PSP_UP);
        m.put(KeyEvent.KEYCODE_DPAD_DOWN, TouchControlsView.PSP_DOWN);
        m.put(KeyEvent.KEYCODE_DPAD_LEFT, TouchControlsView.PSP_LEFT);
        m.put(KeyEvent.KEYCODE_DPAD_RIGHT, TouchControlsView.PSP_RIGHT);
        m.put(KeyEvent.KEYCODE_BUTTON_MODE, ACTION_MENU);
        return m;
    }

    private void load() {
        map.clear();
        String saved = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY, null);
        if (saved == null) {
            map.putAll(defaults());
            return;
        }
        for (String pair : saved.split(",")) {
            int colon = pair.indexOf(':');
            if (colon <= 0) continue;
            try {
                map.put(Integer.parseInt(pair.substring(0, colon)), Integer.parseInt(pair.substring(colon + 1)));
            } catch (NumberFormatException ignored) {
            }
        }
    }

    private void save() {
        StringBuilder text = new StringBuilder();
        for (Map.Entry<Integer, Integer> e : map.entrySet()) {
            if (text.length() > 0) text.append(',');
            text.append(e.getKey()).append(':').append(e.getValue());
        }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString(KEY, text.toString()).apply();
    }

    /** The action bound to this key: a PSP button mask, ACTION_MENU, or 0. */
    int action(int keyCode) {
        Integer action = map.get(keyCode);
        return action == null ? 0 : action;
    }

    /** The PSP buttons bound to this key (0 for unbound keys and the menu). */
    int pspMask(int keyCode) {
        int action = action(keyCode);
        return action == ACTION_MENU ? 0 : action;
    }

    /** Binds `keyCode` as the only key for `action`, taking it from whatever it drove before. */
    void bind(int action, int keyCode) {
        map.values().removeIf(a -> a == action);
        map.remove(keyCode);
        map.put(keyCode, action);
        save();
    }

    void clear(int action) {
        map.values().removeIf(a -> a == action);
        save();
    }

    void reset() {
        map.clear();
        map.putAll(defaults());
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().remove(KEY).apply();
    }

    /** Keys that may not be bound: the system's own. */
    static boolean bindable(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_HOME:
            case KeyEvent.KEYCODE_APP_SWITCH:
            case KeyEvent.KEYCODE_POWER:
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
            case KeyEvent.KEYCODE_UNKNOWN:
                return false;
            default:
                return true;
        }
    }

    String actionName(int action) {
        switch (action) {
            case TouchControlsView.PSP_CROSS: return context.getString(R.string.map_cross);
            case TouchControlsView.PSP_CIRCLE: return context.getString(R.string.map_circle);
            case TouchControlsView.PSP_SQUARE: return context.getString(R.string.map_square);
            case TouchControlsView.PSP_TRIANGLE: return context.getString(R.string.map_triangle);
            case TouchControlsView.PSP_L: return "L";
            case TouchControlsView.PSP_R: return "R";
            case TouchControlsView.PSP_START: return "START";
            case TouchControlsView.PSP_SELECT: return "SELECT";
            case TouchControlsView.PSP_UP: return context.getString(R.string.map_up);
            case TouchControlsView.PSP_DOWN: return context.getString(R.string.map_down);
            case TouchControlsView.PSP_LEFT: return context.getString(R.string.map_left);
            case TouchControlsView.PSP_RIGHT: return context.getString(R.string.map_right);
            case ACTION_MENU: return context.getString(R.string.map_menu);
            default: return "?";
        }
    }

    static String keyName(int keyCode) {
        String name = KeyEvent.keyCodeToString(keyCode);
        if (name.startsWith("KEYCODE_")) name = name.substring(8);
        if (name.startsWith("BUTTON_")) name = name.substring(7);
        switch (name) {
            case "THUMBL": return "L3";
            case "THUMBR": return "R3";
            case "DPAD_UP": return "D-pad ↑";
            case "DPAD_DOWN": return "D-pad ↓";
            case "DPAD_LEFT": return "D-pad ←";
            case "DPAD_RIGHT": return "D-pad →";
            default: return name.replace('_', ' ');
        }
    }

    private String keysFor(int action) {
        List<String> keys = new ArrayList<>();
        for (Map.Entry<Integer, Integer> e : map.entrySet())
            if (e.getValue() == action) keys.add(keyName(e.getKey()));
        return keys.isEmpty() ? context.getString(R.string.map_unbound) : String.join(", ", keys);
    }

    // --- Dialogs ---------------------------------------------------------------------------

    /** The list of actions with their keys; picking one waits for a button. */
    void showDialog(Activity activity, Runnable onClosed) {
        String[] items = new String[ACTIONS.length];
        for (int i = 0; i < ACTIONS.length; ++i)
            items[i] = actionName(ACTIONS[i]) + "  —  " + keysFor(ACTIONS[i]);
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(R.string.map_title)
            .setItems(items, (d, which) -> showCaptureDialog(activity, ACTIONS[which], onClosed))
            .setNeutralButton(R.string.map_reset, (d, w) -> {
                reset();
                showDialog(activity, onClosed);
            })
            .setNegativeButton(R.string.close, null)
            .setOnDismissListener(d -> onClosed.run())
            .show();
    }

    private void showCaptureDialog(Activity activity, int action, Runnable onClosed) {
        final boolean[] done = {false};
        // Triggers that only report an axis are caught through their motion.
        AlertDialog capture = new AlertDialog(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert) {
            @Override public boolean dispatchKeyEvent(KeyEvent event) {
                int code = event.getKeyCode();
                if (code == KeyEvent.KEYCODE_BACK) return super.dispatchKeyEvent(event);
                if (!bindable(code)) return super.dispatchKeyEvent(event);
                if (event.getAction() == KeyEvent.ACTION_UP && !done[0]) {
                    done[0] = true;
                    bind(action, code);
                    dismiss();
                }
                return true;  // nothing else in the dialog reacts to a press
            }

            @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
                if (done[0] || (event.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK)
                    return super.dispatchGenericMotionEvent(event);
                int code = 0;
                if (Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE)) > 0.5f)
                    code = KeyEvent.KEYCODE_BUTTON_L2;
                else if (Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS)) > 0.5f)
                    code = KeyEvent.KEYCODE_BUTTON_R2;
                else if (event.getAxisValue(MotionEvent.AXIS_HAT_Y) < -0.5f) code = KeyEvent.KEYCODE_DPAD_UP;
                else if (event.getAxisValue(MotionEvent.AXIS_HAT_Y) > 0.5f) code = KeyEvent.KEYCODE_DPAD_DOWN;
                else if (event.getAxisValue(MotionEvent.AXIS_HAT_X) < -0.5f) code = KeyEvent.KEYCODE_DPAD_LEFT;
                else if (event.getAxisValue(MotionEvent.AXIS_HAT_X) > 0.5f) code = KeyEvent.KEYCODE_DPAD_RIGHT;
                if (code == 0) return true;
                done[0] = true;
                bind(action, code);
                dismiss();
                return true;
            }
        };
        capture.setTitle(actionName(action));
        capture.setMessage(context.getString(R.string.map_press, actionName(action)));
        capture.setButton(AlertDialog.BUTTON_NEUTRAL, context.getString(R.string.map_clear), (d, w) -> {
            done[0] = true;
            clear(action);
        });
        capture.setButton(AlertDialog.BUTTON_NEGATIVE, context.getString(R.string.cancel), (d, w) -> { });
        // Back to the list, which shows the new binding.
        capture.setOnDismissListener(d -> showDialog(activity, onClosed));
        capture.show();
        // Keep the buttons from taking the first press: the pad's A would click them.
        for (int which : new int[]{AlertDialog.BUTTON_NEUTRAL, AlertDialog.BUTTON_NEGATIVE}) {
            android.widget.Button button = capture.getButton(which);
            if (button != null) button.setFocusable(false);
        }
    }
}
