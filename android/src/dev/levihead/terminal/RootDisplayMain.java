package dev.levihead.terminal;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.Looper;
import android.view.InputEvent;
import android.view.MotionEvent;
import java.lang.reflect.Method;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.DataOutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.io.OutputStreamWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.util.concurrent.ConcurrentLinkedQueue;

/**
 * Root display engine. Run as:
 *   su -c "CLASSPATH=<apk> app_process /system/bin dev.levihead.terminal.RootDisplayMain <filesDir>"
 *
 * Creates a trusted public virtual display that can host the game, launches
 * components on it, injects display-scoped input and writes captured frames.
 */
public class RootDisplayMain {
    private static DisplayManager manager;
    private static VirtualDisplay display;
    private static ImageReader reader;
    private static int displayId = -1;
    private static File filesDir;
    private static String handle = "";
    private static HandlerThread framesThread;
    private static volatile long lastFrame = 0;
    private static LocalServerSocket control;
    private static Process shell;
    private static BufferedWriter shellIn;
    private static LocalServerSocket inputServer;
    private static Object inputManager;
    private static Method injectMethod;
    private static long touchDownTime = 0;
    private static Process touchProcess;
    private static BufferedWriter touchIn;

    private static int flag(String name) {
        try { return DisplayManager.class.getField(name).getInt(null); }
        catch (Throwable t) { return 0; }
    }

    private static Context systemContext() throws Exception {
        if (Looper.myLooper() == null) Looper.prepare();
        Class<?> type = Class.forName("android.app.ActivityThread");
        Object thread = type.getMethod("systemMain").invoke(null);
        return (Context) type.getMethod("getSystemContext").invoke(thread);
    }

    private static void reply(String json) {
        System.out.println(json);
        System.out.flush();
        try (FileOutputStream out = new FileOutputStream(
                new File(filesDir, "debug.log"), true)) {
            out.write((json + "\n").getBytes("UTF-8"));
        } catch (Throwable ignored) {}
    }

    private static void log_command(String text) {
        try (FileWriter w = new FileWriter(
                "/data/user/0/dev.levihead.terminal/files/command_log.txt", true)) {
            w.write(text + "\n");
        } catch (Throwable ignored) {}
    }

    private static void logmsg(String text) {
        try (FileWriter f = new FileWriter(new File(filesDir, "debug.log"), true)) {
            f.write(text + "\n");
        } catch (Throwable ignored) {}
    }

    private static void write(String name, String value) {
        File target = new File(filesDir, name);
        try { target.delete(); } catch (Throwable ignored) {}
        try (FileOutputStream out = new FileOutputStream(target)) {
            out.write(value.getBytes("UTF-8"));
        } catch (Throwable ignored) {}
    }

    private static volatile byte[] videoA, videoB, videoC, videoLatest;
    private static volatile byte[] jpegPendingData;
    private static volatile int videoSeq = 0, frameW = 0, frameH = 0;
    private static final Object videoLock = new Object();
    private static final ConcurrentLinkedQueue<byte[]> videoFree = new ConcurrentLinkedQueue<>();
    private static volatile LocalSocket videoClient;
    private static volatile DataOutputStream videoOut;
    private static volatile boolean videoConnected = false;
    private static volatile long lastJpegAt = 0;
    private static volatile boolean jpegPending = false;
    private static LocalServerSocket videoServer;

    private static void writeJpeg(byte[] data, int w, int h) {
        Bitmap bitmap = null;
        try {
            bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(data));
            File target = new File(filesDir, "frame.jpg");
            File tmp = new File(filesDir, "frame.tmp");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                bitmap.compress(Bitmap.CompressFormat.JPEG, 62, out);
            }
            try {
                java.nio.file.Files.move(tmp.toPath(), target.toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            } catch (Throwable t) {
                target.delete();
                tmp.renameTo(target);
            }
        } catch (Throwable ignored) {
        } finally {
            if (bitmap != null) bitmap.recycle();
        }
    }

    private static void writeJpeg(Bitmap bitmap) {
        try {
            File target = new File(filesDir, "frame.jpg");
            File tmp = new File(filesDir, "frame.tmp");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                bitmap.compress(Bitmap.CompressFormat.JPEG, 62, out);
            }
            try {
                java.nio.file.Files.move(tmp.toPath(), target.toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            } catch (Throwable t) {
                target.delete();
                tmp.renameTo(target);
            }
        } catch (Throwable ignored) {
        }
    }

    private static void startVideo() {
        try {
            videoServer = new LocalServerSocket("levihead.video");
        } catch (Throwable t) {
            logmsg("video server: " + t);
            return;
        }
        Thread accept = new Thread(() -> {
            while (true) {
                try {
                    LocalSocket client = videoServer.accept();
                    try { client.setSendBufferSize(2 * 1024 * 1024); } catch (Throwable ignored) {}
                    DataOutputStream out = new DataOutputStream(client.getOutputStream());
                    out.writeBytes("LHFR");
                    out.writeInt(frameW);
                    out.writeInt(frameH);
                    out.writeInt(4);
                    out.flush();
                    synchronized (videoLock) {
                        try { if (videoOut != null) videoOut.close(); } catch (Throwable ignored) {}
                        try { if (videoClient != null) videoClient.close(); } catch (Throwable ignored) {}
                        videoClient = client;
                        videoOut = out;
                        videoConnected = true;
                        videoLock.notifyAll();
                    }
                    logmsg("video client connected " + frameW + "x" + frameH);
                } catch (Throwable t) {
                    try { Thread.sleep(200); } catch (Throwable ignored) {}
                }
            }
        }, "levihead-video-accept");
        accept.setDaemon(true);
        accept.start();

        Thread writer = new Thread(() -> {
            int last = -1;
            while (true) {
                byte[] data;
                int seq;
                synchronized (videoLock) {
                    while (videoSeq == last) {
                        try { videoLock.wait(250); } catch (Throwable ignored) {}
                        if (!videoConnected) break;
                    }
                    seq = videoSeq;
                    data = videoLatest;
                    videoLatest = null;
                    last = seq;
                }
                DataOutputStream out = videoOut;
                if (out == null || data == null || !videoConnected) {
                    if (data != null) videoFree.add(data);
                    continue;
                }
                try {
                    out.writeInt(data.length);
                    out.write(data);
                    out.flush();
                } catch (Throwable t) {
                    synchronized (videoLock) {
                        try { if (videoOut != null) videoOut.close(); } catch (Throwable ignored) {}
                        try { if (videoClient != null) videoClient.close(); } catch (Throwable ignored) {}
                        videoOut = null;
                        videoClient = null;
                        videoConnected = false;
                    }
                } finally {
                    videoFree.add(data);
                }
            }
        }, "levihead-video-writer");
        writer.setDaemon(true);
        writer.start();

        Thread jpeg = new Thread(() -> {
            while (true) {
                byte[] data = null;
                synchronized (videoLock) {
                    while (!jpegPending) {
                        try { videoLock.wait(500); } catch (Throwable ignored) {}
                    }
                    if (jpegPending) {
                        data = jpegPendingData;
                        jpegPendingData = null;
                        jpegPending = false;
                    }
                }
                if (data != null) writeJpeg(data, frameW, frameH);
            }
        }, "levihead-jpeg");
        jpeg.setDaemon(true);
        jpeg.start();
    }

    private static void startFrames() {
        framesThread = new HandlerThread("levihead-frames");
        framesThread.start();
        reader.setOnImageAvailableListener(r -> {
            Image image = null;
            try {
                image = r.acquireLatestImage();
                if (image == null) return;
                Image.Plane plane = image.getPlanes()[0];
                ByteBuffer buffer = plane.getBuffer();
                int w = r.getWidth(), h = r.getHeight();
                int need = w * h * 4;
                if (buffer.remaining() < need) return;
                long now = android.os.SystemClock.uptimeMillis();
                byte[] dst = videoConnected ? videoFree.poll() : null;
                if (dst != null) {
                    int stride = plane.getRowStride();
                    if (stride == w * 4) {
                        buffer.get(dst, 0, need);
                    } else {
                        for (int y = 0; y < h; y++) {
                            buffer.position(y * stride);
                            buffer.get(dst, y * w * 4, w * 4);
                        }
                    }
                    synchronized (videoLock) {
                        byte[] old = videoLatest;
                        if (old != null) videoFree.add(old);
                        videoLatest = dst;
                        videoSeq++;
                        if (now - lastJpegAt > 200) {
                            lastJpegAt = now;
                            byte[] snap = new byte[need];
                            System.arraycopy(dst, 0, snap, 0, need);
                            jpegPendingData = snap;
                            jpegPending = true;
                        }
                        videoLock.notifyAll();
                    }
                } else if (now - lastJpegAt > 100) {
                    lastJpegAt = now;
                    Bitmap bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                    int stride0 = plane.getRowStride();
                    if (stride0 == w * 4) {
                        bitmap.copyPixelsFromBuffer(buffer);
                    } else {
                        // Padded rows (wide displays): pack before copy,
                        // otherwise copyPixelsFromBuffer shears the image.
                        java.nio.ByteBuffer packed = java.nio.ByteBuffer.allocate(w * h * 4);
                        for (int yy = 0; yy < h; yy++) {
                            buffer.position(yy * stride0);
                            packed.position(yy * w * 4);
                            java.nio.ByteBuffer row = buffer.slice();
                            row.limit(w * 4);
                            packed.put(row);
                        }
                        packed.position(0);
                        bitmap.copyPixelsFromBuffer(packed);
                    }
                    writeJpeg(bitmap);
                    bitmap.recycle();
                }
            } catch (Throwable ignored) {
            } finally {
                if (image != null) image.close();
            }
        }, new Handler(framesThread.getLooper()));
    }

    private static synchronized String create(JSONObject request) throws Exception {
        int width = request.optInt("width", 1920);
        int height = request.optInt("height", 1080);
        int density = request.optInt("density", 240);
        if (display != null) {
            return new JSONObject().put("ok", false).put("code", "DISPLAY_ALREADY_ACTIVE").toString();
        }
        int flags = 0x1
                | 0x8
                | flag("VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH")
                | flag("VIRTUAL_DISPLAY_FLAG_TRUSTED")
                | flag("VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP")
                | flag("VIRTUAL_DISPLAY_FLAG_ROTATES_WITH_CONTENT")
                | flag("VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL")
                | flag("VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED");
        if (Build.VERSION.SDK_INT >= 34) {
            flags |= flag("VIRTUAL_DISPLAY_FLAG_OWN_FOCUS")
                    | flag("VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED");
        }
        frameW = width;
        frameH = height;
        int need = width * height * 4;
        videoA = new byte[need];
        videoB = new byte[need];
        videoC = new byte[need];
        videoFree.clear();
        videoFree.add(videoA);
        videoFree.add(videoB);
        videoFree.add(videoC);
        videoLatest = null;
        videoSeq = 0;
        lastJpegAt = 0;
        reader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 3);
        startFrames();
        startVideo();
        display = manager.createVirtualDisplay("levihead-root", width, height, density,
                reader.getSurface(), flags);
        if (display == null) {
            return new JSONObject().put("ok", false).put("code", "DISPLAY_CREATE_FAILED").toString();
        }
        displayId = display.getDisplay().getDisplayId();
        startInputServer();
        startTouchInjector(displayId);
        handle = java.util.UUID.randomUUID().toString();
        write("vd_id.txt", String.valueOf(displayId));
        return new JSONObject().put("ok", true).put("displayId", displayId)
                .put("handleId", handle).put("width", width).put("height", height).toString();
    }


    private static void cleanLauncherTasks() {
        try {
            Process p = new ProcessBuilder("/system/bin/sh", "-c",
                    "am stack list 2>/dev/null").redirectErrorStream(true).start();
            String out = readAll(p);
            p.waitFor();
            String[] blocks = out.split("(?=RootTask id=)");
            for (String block : blocks) {
                if (!block.contains("org.levimc.launcher")) continue;
                if (block.contains("dev.levihead.terminal")) continue;
                java.util.regex.Matcher m = java.util.regex.Pattern
                        .compile("RootTask id=(\\d+).*?displayId=(\\d+)", java.util.regex.Pattern.DOTALL)
                        .matcher(block);
                if (!m.find()) continue;
                if (!m.group(2).equals(String.valueOf(displayId))) continue;
                String id = m.group(1);
                Process r = new ProcessBuilder("/system/bin/sh", "-c",
                        "am stack remove " + id + " 2>&1").redirectErrorStream(true).start();
                readAll(r);
                r.waitFor();
                logmsg("cleaned launcher task " + id);
            }
        } catch (Throwable t) {
            logmsg("clean tasks failed: " + t);
        }
    }

    private static String launch(JSONObject request) throws Exception {
        String component = request.getString("component");
        String uri = request.optString("uri", "");
        if (component.contains("MainActivity") || uri.startsWith("minecraft://connect/")) {
            cleanLauncherTasks();
        }
        java.util.List<String> cmd = new java.util.ArrayList<>();
        cmd.add("/system/bin/am");
        cmd.add("start");
        cmd.add("--display");
        cmd.add(String.valueOf(displayId));
        cmd.add("-f");
        cmd.add("0x18800000");
        cmd.add("-n");
        cmd.add(component);
        if (!uri.isEmpty()) {
            cmd.add("-a");
            cmd.add("android.intent.action.VIEW");
            cmd.add("-d");
            cmd.add(uri);
        }
        Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
        String output = readAll(p);
        p.waitFor();
        write("launch.txt", output);
        return new JSONObject().put("ok", true).put("component", component)
                .put("displayId", displayId).put("output", output.trim()).toString();
    }

    private static String readAll(Process p) throws Exception {
        StringBuilder text = new StringBuilder();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
            String line;
            while ((line = r.readLine()) != null && text.length() < 4000) {
                text.append(line).append('\n');
            }
        }
        return text.toString();
    }

    private static String exec(String command) throws Exception {
        Process p = new ProcessBuilder("/system/bin/sh", "-c", command)
                .redirectErrorStream(true).start();
        String output = readAll(p);
        p.waitFor();
        return new JSONObject().put("ok", true).put("output", output.trim()).toString();
    }


    private static void initTouchInjection() {
        try {
            Class<?> im = Class.forName("android.hardware.input.InputManager");
            inputManager = im.getMethod("getInstance").invoke(null);
            injectMethod = im.getMethod("injectInputEvent", InputEvent.class, int.class);
            logmsg("touch injection: InputManager ready");
        } catch (Throwable t) {
            logmsg("touch injection unavailable: " + t);
            inputManager = null;
            injectMethod = null;
        }
    }


    private static void startTouchInjector(int id) {
        try {
            String cp = System.getenv("CLASSPATH");
            if (cp == null || cp.isEmpty()) {
                logmsg("touch injector: CLASSPATH is empty");
                return;
            }
            String cmd = "CLASSPATH=" + cp
                    + " /system/bin/app_process /system/bin dev.levihead.terminal.TouchInjector "
                    + id;
            touchProcess = new ProcessBuilder("/system/bin/su", "2000", "-c", cmd)
                    .redirectErrorStream(true).start();
            touchIn = new BufferedWriter(
                    new OutputStreamWriter(touchProcess.getOutputStream()));
            Thread drain = new Thread(() -> {
                try (BufferedReader r = new BufferedReader(
                        new InputStreamReader(touchProcess.getInputStream()))) {
                    String l;
                    while ((l = r.readLine()) != null) logmsg("touch-injector: " + l);
                } catch (Throwable ignored) {}
            }, "levihead-touch-drain");
            drain.setDaemon(true);
            drain.start();
            logmsg("touch injector started");
        } catch (Throwable t) {
            logmsg("touch injector failed: " + t);
            touchIn = null;
            touchProcess = null;
        }
    }

    private static synchronized String injectTouch(String action, int x, int y) throws Exception {
        if (touchIn != null) {
            try {
                touchIn.write(action + " " + x + " " + y + "\n");
                touchIn.flush();
                return new JSONObject().put("ok", true).put("mode", "shell-injector")
                        .put("action", action).put("x", x).put("y", y).toString();
            } catch (Throwable t) {
                logmsg("touch injector write failed: " + t);
                touchIn = null;
            }
        }
        long now = android.os.SystemClock.uptimeMillis();
        if (injectMethod != null && inputManager != null) {
            int a = action.equals("down") ? MotionEvent.ACTION_DOWN
                    : action.equals("up") ? MotionEvent.ACTION_UP
                    : MotionEvent.ACTION_MOVE;
            if (a == MotionEvent.ACTION_DOWN || touchDownTime == 0) touchDownTime = now;
            MotionEvent ev = null;
            try {
                ev = MotionEvent.obtain(touchDownTime, now, a, x, y, 0);
                try {
                    MotionEvent.class.getMethod("setDisplayId", int.class)
                            .invoke(ev, displayId);
                } catch (Throwable t) {
                    ev.recycle();
                    return input("motionevent", action.toUpperCase(),
                            String.valueOf(x), String.valueOf(y));
                }
                injectMethod.invoke(inputManager, ev, 0);
                if (a == MotionEvent.ACTION_UP) touchDownTime = 0;
                return new JSONObject().put("ok", true).put("mode", "inputmanager")
                        .put("action", action).put("x", x).put("y", y).toString();
            } catch (Throwable t) {
                logmsg("inject touch failed: " + t);
            } finally {
                if (ev != null) ev.recycle();
            }
        }
        // Fallback: keep the old shell path working.
        return input("motionevent", action.toUpperCase(), String.valueOf(x), String.valueOf(y));
    }


    private static synchronized String injectMulti(String kind, int index,
                                                   JSONArray pointers) throws Exception {
        if (pointers == null || pointers.length() == 0)
            return new JSONObject().put("ok", false).put("error", "no pointers").toString();
        if (touchIn != null) {
            StringBuilder line = new StringBuilder("m ").append(kind).append(' ')
                    .append(index).append(' ').append(pointers.length());
            for (int i = 0; i < pointers.length(); i++) {
                JSONArray p = pointers.getJSONArray(i);
                line.append(' ').append(p.getInt(0)).append(' ')
                        .append(p.getInt(1)).append(' ').append(p.getInt(2));
            }
            line.append('\n');
            try {
                touchIn.write(line.toString());
                touchIn.flush();
                return new JSONObject().put("ok", true).put("mode", "shell-injector")
                        .put("kind", kind).put("pointers", pointers.length()).toString();
            } catch (Throwable t) {
                logmsg("multi inject write failed: " + t);
                touchIn = null;
            }
        }
        // Single-pointer fallback only.
        if (pointers.length() == 1) {
            JSONArray p = pointers.getJSONArray(0);
            String single = kind.equals("pointer_down") ? "down"
                    : kind.equals("pointer_up") ? "up" : kind;
            return injectTouch(single, p.getInt(1), p.getInt(2));
        }
        return new JSONObject().put("ok", false)
                .put("error", "multi-touch injector unavailable").toString();
    }

    private static void startInputServer() {
        try {
            inputServer = new LocalServerSocket("levihead.input");
        } catch (Throwable t) {
            logmsg("input server: " + t);
            return;
        }
        Thread t = new Thread(() -> {
            while (true) {
                try {
                    final LocalSocket client = inputServer.accept();
                    Thread h = new Thread(() -> {
                        try (LocalSocket c = client;
                             BufferedReader in = new BufferedReader(
                                     new InputStreamReader(c.getInputStream()))) {
                            String line;
                            while ((line = in.readLine()) != null) {
                                String[] p = line.trim().split("\\s+");
                                if (p.length < 3) continue;
                                String action = p[0];
                                if (!action.equals("down") && !action.equals("move")
                                        && !action.equals("up") && !action.equals("tap")) continue;
                                try {
                                    int x = Integer.parseInt(p[1]);
                                    int y = Integer.parseInt(p[2]);
                                    if (action.equals("tap")) {
                                        injectTouch("down", x, y);
                                        injectTouch("up", x, y);
                                    } else {
                                        injectTouch(action, x, y);
                                    }
                                } catch (Throwable ignored) {}
                            }
                        } catch (Throwable ignored) {}
                    }, "levihead-input-client");
                    h.setDaemon(true);
                    h.start();
                } catch (Throwable ignored) {
                }
            }
        }, "levihead-input");
        t.setDaemon(true);
        t.start();
    }

    private static synchronized String input(String... args) throws Exception {
        if (shell == null) {
            shell = new ProcessBuilder("/system/bin/sh").start();
            shellIn = new BufferedWriter(new OutputStreamWriter(shell.getOutputStream()));
            Thread drain = new Thread(() -> {
                try (BufferedReader r = new BufferedReader(
                        new InputStreamReader(shell.getInputStream()))) {
                    while (r.readLine() != null) {}
                } catch (Throwable ignored) {}
            }, "levihead-shell-drain");
            drain.setDaemon(true);
            drain.start();
        }
        StringBuilder line = new StringBuilder("input -d ").append(displayId).append(' ');
        for (String arg : args) line.append(arg).append(' ');
        line.append(">/dev/null 2>&1\n");
        shellIn.write(line.toString());
        shellIn.flush();
        return new JSONObject().put("ok", true).toString();
    }

    private static String execText(String command) throws Exception {
        Process p = new ProcessBuilder("/system/bin/sh", "-c", command)
                .redirectErrorStream(true).start();
        String output = readAll(p);
        p.waitFor();
        return output;
    }

    private static String disableLogcat() {
        try {
            String path = "/data/user/0/org.levimc.launcher/shared_prefs/feature_settings.xml";
            String text = execText("cat " + path);
            text = text.replace("logcatOverlayEnabled&quot;:true",
                    "logcatOverlayEnabled&quot;:false");
            String encoded = android.util.Base64.encodeToString(
                    text.getBytes("UTF-8"), android.util.Base64.NO_WRAP);
            execText("echo " + encoded + " | base64 -d > " + path);
            return new JSONObject().put("ok", true).toString();
        } catch (Throwable t) {
            return "{\"ok\":false,\"code\":\"PREFS_FAILED\"}";
        }
    }

    private static String logcatButton(String id) {
        try {
            String dump = execText("dumpsys activity top | grep -E \"btn_close|btn_clear\"");
            for (String line : dump.split("\\n")) {
                if (!line.contains(id)) continue;
                java.util.regex.Matcher m = java.util.regex.Pattern
                        .compile("(\\d+),(\\d+)-(\\d+),(\\d+)").matcher(line);
                if (m.find()) {
                    int x = (Integer.parseInt(m.group(1)) + Integer.parseInt(m.group(3))) / 2;
                    int y = (Integer.parseInt(m.group(2)) + Integer.parseInt(m.group(4))) / 2;
                    return input("tap", String.valueOf(x), String.valueOf(y));
                }
            }
            return new JSONObject().put("ok", false).put("code", "BUTTON_NOT_FOUND").toString();
        } catch (Throwable t) {
            return "{\"ok\":false,\"code\":\"LOGCAT_FAILED\"}";
        }
    }

    private static String uiTap(String id) {
        try {
            String dump = execText("dumpsys activity top | grep -F \"app:id/" + id + "\"");
            for (String line : dump.split("\\n")) {
                if (!line.contains("app:id/" + id)) continue;
                java.util.regex.Matcher m = java.util.regex.Pattern
                        .compile("(\\d+),(\\d+)-(\\d+),(\\d+)").matcher(line);
                if (m.find()) {
                    int x = (Integer.parseInt(m.group(1)) + Integer.parseInt(m.group(3))) / 2;
                    int y = (Integer.parseInt(m.group(2)) + Integer.parseInt(m.group(4))) / 2;
                    return input("tap", String.valueOf(x), String.valueOf(y));
                }
            }
            return new JSONObject().put("ok", false).put("code", "UI_TARGET_NOT_FOUND").toString();
        } catch (Throwable t) {
            return "{\"ok\":false,\"code\":\"UI_TAP_FAILED\"}";
        }
    }

    private static String process(JSONObject request) {
        String action = request.optString("action");
        try {
            if (action.equals("create")) return create(request);
            if (action.equals("launch")) return launch(request);
            if (action.equals("touch"))
                return injectMulti(request.getString("kind"),
                        request.optInt("index", 0), request.getJSONArray("pointers"));
            if (action.equals("down") || action.equals("move") || action.equals("up"))
                return injectTouch(action, request.getInt("x"), request.getInt("y"));
            if (action.equals("tap"))
                return input("swipe", String.valueOf(request.getInt("x")),
                        String.valueOf(request.getInt("y")),
                        String.valueOf(request.getInt("x")),
                        String.valueOf(request.getInt("y")), "80");
            if (action.equals("swipe"))
                return input("swipe", String.valueOf(request.getInt("x1")),
                        String.valueOf(request.getInt("y1")),
                        String.valueOf(request.getInt("x2")),
                        String.valueOf(request.getInt("y2")),
                        String.valueOf(request.optInt("durationMs", 300)));
            if (action.equals("key"))
                return input("keyevent", String.valueOf(request.getInt("keyCode")));
            if (action.equals("text")) return input("text", request.getString("value"));
            if (action.equals("exec")) return exec(request.getString("command"));
            if (action.equals("play")) {
                String world = request.optString("world", "My World");
                // A running game ignores a second connect URI.  Cold-start so
                // Minecraft's LocalWorldConnectArgumentHandler handles it once.
                exec("am force-stop org.levimc.launcher");
                try { Thread.sleep(1400); } catch (Throwable ignored) {}
                return launch(new JSONObject().put("component",
                        "org.levimc.launcher/.ui.activities.IntentHandler")
                        .put("uri", "minecraft://connect/?localWorld="
                                + world.replace(" ", "%20")));
            }
            if (action.equals("slash")) {
                String cmd = request.getString("command").replace(" ", "%20");
                return launch(new JSONObject().put("component",
                        "org.levimc.launcher/.ui.activities.IntentHandler")
                        .put("uri", "minecraft://slashcommand/" + cmd));
            }
            if (action.equals("ui_tap")) return uiTap(request.getString("id"));
            if (action.equals("inventory")) return input("keyevent", "33");
            if (action.equals("hold"))
                return input("keyevent", "--duration",
                        String.valueOf(request.optInt("ms", 600)),
                        String.valueOf(request.getInt("keyCode")));
            if (action.equals("jump")) return input("keyevent", "62");
            if (action.equals("attack")) return input("swipe", "960", "540", "960", "540", "80");
            if (action.equals("place")) return input("swipe", "960", "540", "960", "540", "300");
            if (action.equals("pick")) return input("swipe", "960", "540", "960", "540", "500");
            if (action.equals("scroll")) {
                int x = request.optInt("x", 960), y = request.optInt("y", 540);
                int delta = request.optInt("delta", 200);
                return input("swipe", String.valueOf(x), String.valueOf(y),
                        String.valueOf(x), String.valueOf(y + delta), "300");
            }
            if (action.equals("look")) {
                int dx = request.optInt("dx", 100);
                int steps = 10;
                input("motionevent", "DOWN", "960", "540");
                for (int i = 1; i <= steps; i++)
                    input("motionevent", "MOVE",
                            String.valueOf(960 + dx * i / steps), "540");
                return input("motionevent", "UP",
                        String.valueOf(960 + dx), "540");
            }
            if (action.equals("cheat")) {
                String cmd = request.getString("command").replace(" ", "%20");
                return launch(new JSONObject().put("component",
                        "org.levimc.launcher/.ui.activities.IntentHandler")
                        .put("uri", "minecraft://slashcommand/" + cmd));
            }
            if (action.equals("exit")) return input("keyevent", "111");
            if (action.equals("enter")) return input("keyevent", "66");
            if (action.equals("disable_logcat")) return disableLogcat();
            if (action.equals("close_logcat")) return logcatButton("btn_close");
            if (action.equals("clear_logcat")) return logcatButton("btn_clear");
            if (action.equals("shot")) {
                String path = request.optString("path", "/sdcard/levihead/levihead-shot.jpg");
                exec("mkdir -p /sdcard/levihead && cp " + new File(filesDir, "frame.jpg").getAbsolutePath() + " " + path);
                return new JSONObject().put("ok", true).put("path", path).toString();
            }
            if (action.equals("status"))
                return new JSONObject().put("ok", true).put("displayId", displayId)
                        .put("handleId", handle).toString();
            if (action.equals("close")) {
                if (display != null) display.release();
                display = null;
                return new JSONObject().put("ok", true).put("closed", true).toString();
            }
            return new JSONObject().put("ok", false).put("code", "UNSUPPORTED").toString();
        } catch (Throwable e) {
            try {
                return new JSONObject().put("ok", false).put("code", "ROOT_OPERATION_FAILED")
                        .put("detail", e.getClass().getSimpleName() + ": " + e.getMessage()).toString();
            } catch (Throwable ignored) {
                return "{\"ok\":false,\"code\":\"ROOT_OPERATION_FAILED\"}";
            }
        }
    }

    public static void main(String[] args) {
        try {
            filesDir = new File(args.length > 0 ? args[0]
                    : "/data/user/0/dev.levihead.terminal/files");
            filesDir.mkdirs();
            try (FileOutputStream out = new FileOutputStream(
                    new File(filesDir, "debug.log"))) {
                out.write("start\n".getBytes("UTF-8"));
            }
            Context context = systemContext();
            manager = context.getSystemService(DisplayManager.class);
            initTouchInjection();
            reply(new JSONObject().put("ok", true).put("ready", true).toString());
            try { control = new LocalServerSocket("levihead.engine"); }
            catch (Throwable t) { control = null; logmsg("local socket: " + t); }
            Thread server = control == null ? null : new Thread(() -> {
                while (true) {
                    try (LocalSocket client = control.accept()) {
                        BufferedReader in = new BufferedReader(
                                new InputStreamReader(client.getInputStream()));
                        String line = in.readLine();
                        if (line == null) continue;
                        log_command(line);
                        String response;
                        try { response = process(new JSONObject(line)); }
                        catch (Throwable t) { response = new JSONObject().put("ok", false)
                                .put("code", "BAD_REQUEST").toString(); }
                        client.getOutputStream().write((response + "\n").getBytes("UTF-8"));
                        client.getOutputStream().flush();
                    } catch (Throwable ignored) { break; }
                }
            }, "levihead-control");
            if (server != null) { server.setDaemon(true); server.start(); }
            Thread tcp = new Thread(() -> {
                try (ServerSocket listener = new ServerSocket(27402, 8,
                        InetAddress.getByName("127.0.0.1"))) {
                    while (true) {
                        try (Socket client = listener.accept()) {
                            BufferedReader in = new BufferedReader(
                                    new InputStreamReader(client.getInputStream()));
                            String line = in.readLine();
                            if (line == null) continue;
                            log_command(line);
                            String response;
                            try { response = process(new JSONObject(line)); }
                            catch (Throwable t) { response = "{\"ok\":false,\"code\":\"BAD_REQUEST\"}"; }
                            client.getOutputStream().write((response + "\n").getBytes("UTF-8"));
                            client.getOutputStream().flush();
                        } catch (Throwable ignored) { break; }
                    }
                } catch (Throwable t) { logmsg("tcp control: " + t); }
            }, "levihead-tcp");
            tcp.setDaemon(true);
            tcp.start();
            BufferedReader stdin = new BufferedReader(new InputStreamReader(System.in));
            String line;
            while ((line = stdin.readLine()) != null) {
                log_command(line);
                JSONObject request;
                try { request = new JSONObject(line); }
                catch (Exception e) { reply(new JSONObject().put("ok", false)
                        .put("code", "INVALID_JSON").toString()); continue; }
                String response = process(request);
                reply(response);
                if ("close".equals(request.optString("action"))) break;
            }
        } catch (Throwable e) {
            reply("{\"ok\":false,\"code\":\"ROOT_ENGINE_FAILED\",\"detail\":\""
                    + e.getClass().getSimpleName() + ": "
                    + String.valueOf(e.getMessage()).replace("\"", "'") + "\"}");
        } finally {
            try { if (display != null) display.release(); } catch (Throwable ignored) {}
            try { if (control != null) control.close(); } catch (Throwable ignored) {}
            try { if (videoServer != null) videoServer.close(); } catch (Throwable ignored) {}
            try { if (videoClient != null) videoClient.close(); } catch (Throwable ignored) {}
            try { if (reader != null) reader.close(); } catch (Throwable ignored) {}
            try { if (framesThread != null) framesThread.quitSafely(); } catch (Throwable ignored) {}
            System.exit(0);
        }
    }
}
