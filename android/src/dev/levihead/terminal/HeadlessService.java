package dev.levihead.terminal;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

/** Owns the root display engine and exposes a local JSON control socket. */
public class HeadlessService extends Service {
    private static final int CONTROL_PORT = 27401;
    private Process engine;
    private BufferedWriter engineIn;
    private final LinkedBlockingQueue<String> replies = new LinkedBlockingQueue<>();
    private final Object writeLock = new Object();
    private final Object commandLock = new Object();
    private volatile boolean running = true;

    private void note(String text) {
        Log.i("LeviHead", text);
        try (FileWriter w = new FileWriter(new File(getFilesDir(), "vd.log"), true)) {
            w.write(text + "\n");
        } catch (Throwable ignored) {}
    }

    @Override public void onCreate() { super.onCreate(); }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        startForegroundNotification();
        if (engine == null) startEngine(intent);
        return START_STICKY;
    }

    private void startForegroundNotification() {
        try {
            NotificationManager nm = getSystemService(NotificationManager.class);
            nm.createNotificationChannel(new NotificationChannel(
                    "levihead", "LeviHead", NotificationManager.IMPORTANCE_MIN));
            Notification n = new Notification.Builder(this, "levihead")
                    .setSmallIcon(android.R.drawable.ic_menu_info_details)
                    .setContentTitle("LeviHead root engine").build();
            if (Build.VERSION.SDK_INT >= 34) {
                startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            } else {
                startForeground(1, n);
            }
        } catch (Throwable t) { note("foreground: " + t); }
    }

    private static String quote(String value) {
        return "'" + value.replace("'", "'\\''") + "'";
    }

    private void startEngine(Intent intent) {
        try {
            File files = getFilesDir();
            String apk = getApplicationInfo().sourceDir;
            String command = "CLASSPATH=" + quote(apk)
                    + " /system/bin/app_process /system/bin "
                    + RootDisplayMain.class.getName() + " " + quote(files.getAbsolutePath());
            engine = new ProcessBuilder("su", "-c", command)
                    .redirectErrorStream(false).start();
            engineIn = new BufferedWriter(new OutputStreamWriter(engine.getOutputStream()));
            BufferedReader out = new BufferedReader(
                    new InputStreamReader(engine.getInputStream()));
            Thread reader = new Thread(() -> {
                try {
                    String line;
                    while ((line = out.readLine()) != null) {
                        replies.offer(line);
                        note("engine: " + line);
                    }
                } catch (Throwable t) { note("engine reader: " + t); }
            }, "levihead-engine-reader");
            reader.setDaemon(true);
            reader.start();
            Thread control = new Thread(this::controlLoop, "levihead-control");
            control.setDaemon(true);
            control.start();

            int dw = 1920, dh = 1080, dd = 240;
            File displayCfg = new File(getFilesDir(), "display.conf");
            if (displayCfg.exists()) {
                try (BufferedReader cr = new BufferedReader(new FileReader(displayCfg))) {
                    String cl;
                    while ((cl = cr.readLine()) != null) {
                        cl = cl.trim();
                        int eq = cl.indexOf('=');
                        if (eq <= 0) continue;
                        String k = cl.substring(0, eq).trim();
                        String v = cl.substring(eq + 1).trim();
                        try {
                            if (k.equals("width")) dw = Integer.parseInt(v);
                            else if (k.equals("height")) dh = Integer.parseInt(v);
                            else if (k.equals("density")) dd = Integer.parseInt(v);
                        } catch (Throwable ignored) {}
                    }
                } catch (Throwable ignored) {}
            }
            dw = Math.max(640, Math.min(1920, dw));
            dh = Math.max(360, Math.min(1080, dh));
            dd = Math.max(96, Math.min(320, dd));
            send("{\"action\":\"create\",\"width\":" + dw + ",\"height\":" + dh
                    + ",\"density\":" + dd + ","
                    + "\"rotation\":0,\"allowScreenOff\":true,\"idleTimeoutMinutes\":60}");
            try { send("{\"action\":\"disable_logcat\"}"); } catch (Throwable ignored) {}
            String world = intent == null ? null : intent.getStringExtra("world");
            String uri = intent == null ? null : intent.getDataString();
            try { send("{\"action\":\"exec\",\"command\":\"cmd display enable-display " + readVid() + " ; cmd display power-reset " + readVid() + "\"}"); } catch (Throwable ignored) {}
            if (uri != null && uri.startsWith("minecraft://")) {
                send("{\"action\":\"launch\",\"component\":"
                        + JSONObject.quote("org.levimc.launcher/.ui.activities.IntentHandler")
                        + ",\"uri\":" + JSONObject.quote(uri) + "}");
            } else if (world != null && !world.isEmpty()) {
                send("{\"action\":\"launch\",\"component\":"
                        + JSONObject.quote("org.levimc.launcher/.ui.activities.IntentHandler")
                        + ",\"uri\":" + JSONObject.quote(
                        "minecraft://connect/?localWorld=" + world.replace(" ", "%20")) + "}");
            } else {
                send("{\"action\":\"launch\",\"component\":"
                        + JSONObject.quote("org.levimc.launcher/.ui.activities.MainActivity") + "}");
            }
            Thread dismiss = new Thread(() -> {
                try { Thread.sleep(7000);
                    note("logcat: " + send("{\"action\":\"clear_logcat\"}"));
                    note("logcat: " + send("{\"action\":\"close_logcat\"}"));
                } catch (Throwable t) { note("dismiss: " + t); }
            }, "levihead-dismiss");
            dismiss.setDaemon(true);
            dismiss.start();
            Thread logs = new Thread(() -> {
                try {
                    write("launcher_log.txt", "waiting for launcher log...\n");
                    Process log = new ProcessBuilder("/system/bin/logcat", "-v", "threadtime").start();
                    BufferedReader logReader = new BufferedReader(
                            new InputStreamReader(log.getInputStream()));
                    String line;
                    java.util.ArrayDeque<String> buffer = new java.util.ArrayDeque<>();
                    while ((line = logReader.readLine()) != null) {
                        if (!line.toLowerCase().matches(
                                ".*(levimc|minecraft|levihead|levimod|leviframe|androidruntime|crash).*")) continue;
                        buffer.addLast(line);
                        while (buffer.size() > 160) buffer.removeFirst();
                        StringBuilder text = new StringBuilder();
                        for (String entry : buffer) text.append(entry).append('\n');
                        write("launcher_log.txt", text.toString());
                    }
                } catch (Throwable t) { note("logcat: " + t); }
            }, "levihead-logcat");
            logs.setDaemon(true);
            logs.start();
            Thread shots = new Thread(() -> {
                while (running) {
                    try { Thread.sleep(5000);
                        send("{\"action\":\"shot\",\"path\":\"/sdcard/levihead/levihead-bg.jpg\"}");
                    } catch (Throwable t) { note("shot: " + t); }
                }
            }, "levihead-shots");
            shots.setDaemon(true);
            shots.start();
        } catch (Throwable t) {
            note("engine start: " + t);
        }
    }

    private void write(String name, String text) {
        try (FileWriter w = new FileWriter(new File(getFilesDir(), name))) { w.write(text); }
        catch (Throwable ignored) {}
    }

    private String readVid() {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(
                new File(getFilesDir(), "vd_id.txt")))) {
            String line = r.readLine();
            return line == null ? "0" : line.trim();
        } catch (Throwable t) { return "0"; }
    }

    private String send(String json) throws Exception {
        synchronized (commandLock) {
        synchronized (writeLock) {
            if (engineIn == null) throw new IllegalStateException("engine not running");
            engineIn.write(json);
            engineIn.newLine();
            engineIn.flush();
        }
        String reply = replies.poll(6, TimeUnit.SECONDS);
        return reply == null ? "{\"ok\":false,\"code\":\"ENGINE_TIMEOUT\"}" : reply;
        }
    }

    private void controlLoop() {
        try (ServerSocket server = new ServerSocket(CONTROL_PORT, 8,
                InetAddress.getByName("127.0.0.1"))) {
            note("control socket on " + CONTROL_PORT);
            while (running) {
                try (Socket client = server.accept()) {
                    BufferedReader in = new BufferedReader(
                            new InputStreamReader(client.getInputStream()));
                    BufferedWriter out = new BufferedWriter(
                            new OutputStreamWriter(client.getOutputStream()));
                    String line;
                    while ((line = in.readLine()) != null) {
                        String reply = send(line);
                        out.write(reply);
                        out.newLine();
                        out.flush();
                    }
                } catch (Throwable t) { note("control: " + t); }
            }
        } catch (Throwable t) { note("control server: " + t); }
    }

    @Override public void onDestroy() {
        running = false;
        try { if (engineIn != null) engineIn.close(); } catch (Throwable ignored) {}
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
