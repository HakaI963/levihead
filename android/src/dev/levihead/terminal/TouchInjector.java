package dev.levihead.terminal;

import android.hardware.input.InputManager;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.lang.reflect.Method;

/**
 * Shell-UID touch injector.  The root display engine starts this through
 * `su 2000 -c app_process ...`; shell has INJECT_EVENTS, root app_process does
 * not.  One process is kept alive and receives compact `down/move/up x y`
 * lines over stdin.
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
                if (p.length < 3) continue;
                String a = p[0];
                int x, y;
                try {
                    x = Integer.parseInt(p[1]);
                    y = Integer.parseInt(p[2]);
                } catch (Throwable ignored) {
                    continue;
                }
                int action = a.equals("down") ? MotionEvent.ACTION_DOWN
                        : a.equals("up") ? MotionEvent.ACTION_UP
                        : MotionEvent.ACTION_MOVE;
                long now = android.os.SystemClock.uptimeMillis();
                if (action == MotionEvent.ACTION_DOWN || downTime == 0) downTime = now;
                MotionEvent ev = null;
                try {
                    ev = MotionEvent.obtain(downTime, now, action, x, y, 0);
                    ev.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                    setDisplay.invoke(ev, displayId);
                    inject.invoke(manager, ev, 0);
                    if (action == MotionEvent.ACTION_UP) downTime = 0;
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
