package dev.levihead.terminal;

import android.hardware.input.InputManager;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.lang.reflect.Method;
import java.util.ArrayList;

/**
 * Shell-UID multi-touch injector.
 *
 * Protocol (stdin, one line per event):
 *   m <kind> <index> <n> <id> <x> <y> <id> <x> <y> ...
 * kind = down | pointer_down | move | pointer_up | up | cancel
 *
 * The line always carries the complete pointer snapshot for that event, in
 * MotionEvent pointer order, so the injector does not need to guess.
 */
public final class TouchInjector {
    public static void main(String[] args) {
        int displayId = -1;
        try {
            if (args.length > 0) displayId = Integer.parseInt(args[0]);
        } catch (Throwable ignored) {
        }
        try {
            try {
                if (android.os.Looper.myLooper() == null) android.os.Looper.prepare();
                Class<?> at = Class.forName("android.app.ActivityThread");
                at.getMethod("systemMain").invoke(null);
            } catch (Throwable t) {
                System.err.println("system context: " + t);
            }
            Class<?> imClass = Class.forName("android.hardware.input.InputManager");
            Object manager = imClass.getMethod("getInstance").invoke(null);
            Method inject = imClass.getMethod("injectInputEvent", InputEvent.class, int.class);
            Method setDisplay = MotionEvent.class.getMethod("setDisplayId", int.class);
            BufferedReader in = new BufferedReader(new InputStreamReader(System.in));
            String line;
            long downTime = 0;
            while ((line = in.readLine()) != null) {
                String[] p = line.trim().split("\\s+");
                if (p.length < 4 || !p[0].equals("m")) continue;
                String kind = p[1];
                int index, count;
                try {
                    index = Integer.parseInt(p[2]);
                    count = Integer.parseInt(p[3]);
                } catch (Throwable ignored) {
                    continue;
                }
                if (count <= 0 || count > 10 || p.length < 4 + count * 3) continue;
                ArrayList<Integer> ids = new ArrayList<>();
                ArrayList<Integer> xs = new ArrayList<>();
                ArrayList<Integer> ys = new ArrayList<>();
                for (int i = 0; i < count; i++) {
                    try {
                        ids.add(Integer.parseInt(p[4 + i * 3]));
                        xs.add(Integer.parseInt(p[5 + i * 3]));
                        ys.add(Integer.parseInt(p[6 + i * 3]));
                    } catch (Throwable ignored) {
                        ids.clear();
                        break;
                    }
                }
                if (ids.size() != count) continue;
                int action = MotionEvent.ACTION_MOVE;
                if (kind.equals("down")) action = MotionEvent.ACTION_DOWN;
                else if (kind.equals("pointer_down"))
                    action = MotionEvent.ACTION_POINTER_DOWN
                            | (index << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
                else if (kind.equals("pointer_up"))
                    action = MotionEvent.ACTION_POINTER_UP
                            | (index << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
                else if (kind.equals("up")) action = MotionEvent.ACTION_UP;
                else if (kind.equals("cancel")) action = MotionEvent.ACTION_CANCEL;
                long now = android.os.SystemClock.uptimeMillis();
                if (action == MotionEvent.ACTION_DOWN || downTime == 0) downTime = now;
                MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[count];
                MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[count];
                for (int i = 0; i < count; i++) {
                    props[i] = new MotionEvent.PointerProperties();
                    props[i].id = ids.get(i);
                    props[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
                    coords[i] = new MotionEvent.PointerCoords();
                    coords[i].x = xs.get(i);
                    coords[i].y = ys.get(i);
                    coords[i].pressure = 1.0f;
                    coords[i].size = 1.0f;
                }
                MotionEvent ev = null;
                try {
                    ev = MotionEvent.obtain(downTime, now, action, count, props, coords,
                            0, 0, 1.0f, 1.0f, 0, 0,
                            InputDevice.SOURCE_TOUCHSCREEN, 0);
                    setDisplay.invoke(ev, displayId);
                    inject.invoke(manager, ev, 0);
                    if (action == MotionEvent.ACTION_UP
                            || action == MotionEvent.ACTION_CANCEL) downTime = 0;
                } catch (Throwable t) {
                    System.err.println("inject: " + t);
                } finally {
                    if (ev != null) ev.recycle();
                }
            }
        } catch (Throwable t) {
            t.printStackTrace();
        }
    }
}
