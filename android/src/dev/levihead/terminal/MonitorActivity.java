package dev.levihead.terminal;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Handler;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.DataInputStream;
import java.io.File;
import java.io.FileReader;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/** LeviHead Terminal: mist-glass studio, buttons on top, game left, live logs right. */
public class MonitorActivity extends Activity {
    private static final int PAGE_TOP = Color.rgb(235, 241, 254);
    private static final int PAGE_BOTTOM = Color.rgb(246, 247, 252);
    private static final int CARD = Color.rgb(255, 255, 255);
    private static final int ACCENT = Color.rgb(52, 199, 123);
    private static final int ACCENT_PRESSED = Color.rgb(38, 150, 92);
    private static final int INK = Color.rgb(24, 34, 30);
    private static final int MUTED = Color.rgb(110, 126, 118);
    private static final String PREVIEW = "/sdcard/levihead/preview";

    private TextView status, meta, logText, bottomLine;
    private ImageView frameView, previewView;
    private View previewOverlay;
    private String previewMode = "iso";
    private int previewYaw = 0, previewPitch = 1;
    private float dragX, dragY;
    private boolean dragging;

    private final Handler handler = new Handler();
    private final ExecutorService workers = Executors.newSingleThreadExecutor();
    private final AtomicBoolean decoding = new AtomicBoolean(false);
    private final AtomicBoolean uiBusy = new AtomicBoolean(false);
    private volatile boolean videoActive = false, videoStopped = false;
    private volatile LocalSocket videoSocket;
    private Thread videoThread;
    private volatile Bitmap lastDisplayed;
    private final BlockingQueue<String> touchQueue = new ArrayBlockingQueue<>(256);
    private volatile LocalSocket inputSocket;
    private volatile boolean inputStopped = false;
    private Thread inputThread;
    private volatile long lastFrameTime = -1;
    private volatile int width = 1920, height = 1080;
    private int frameCount = 0, fps = 0;
    private long fpsWindow = 0;

    private int dp(int v) { return (int) (v * getResources().getDisplayMetrics().density + .5f); }

    private String command(String json) {
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress("levihead.engine"));
            BufferedWriter out = new BufferedWriter(new OutputStreamWriter(socket.getOutputStream()));
            out.write(json); out.newLine(); out.flush();
            BufferedReader in = new BufferedReader(new InputStreamReader(socket.getInputStream()));
            String reply = in.readLine();
            return reply == null ? "no reply" : reply;
        } catch (Throwable t) { return "offline"; }
    }

    private String readAll(File f) {
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            StringBuilder b = new StringBuilder(); String line; int n = 0;
            while ((line = r.readLine()) != null && n++ < 500) b.append(line).append('\n');
            return b.toString();
        } catch (Throwable t) { return ""; }
    }

    private final Runnable framePoll = new Runnable() {
        @Override public void run() {
            if (!videoActive) {
                File frame = new File(getFilesDir(), "frame.jpg");
                if (frame.exists() && frame.lastModified() != lastFrameTime) {
                    lastFrameTime = frame.lastModified();
                    frameCount++;
                    long now = System.currentTimeMillis();
                    if (now - fpsWindow >= 1000) {
                        fps = (int) (frameCount * 1000L / Math.max(1L, now - fpsWindow));
                        frameCount = 0; fpsWindow = now;
                    }
                    if (decoding.compareAndSet(false, true)) {
                        workers.execute(() -> {
                            try {
                                BitmapFactory.Options o = new BitmapFactory.Options();
                                o.inSampleSize = 2;
                                o.inPreferredConfig = Bitmap.Config.RGB_565;
                                Bitmap bitmap = BitmapFactory.decodeFile(frame.getAbsolutePath(), o);
                                if (bitmap != null) {
                                    final Bitmap b = bitmap;
                                    final int fw = b.getWidth() * 2, fh = b.getHeight() * 2;
                                    runOnUiThread(() -> { frameView.setImageBitmap(b); width = fw; height = fh; });
                                }
                            } catch (Throwable ignored) {
                            } finally { decoding.set(false); }
                        });
                    }
                }
            }
            handler.postDelayed(this, 250);
        }
    };

    private final Runnable statusPoll = new Runnable() {
        @Override public void run() {
            workers.execute(() -> {
                final String logs = readAll(new File(
                        "/data/user/0/dev.levihead.terminal/files/command_log.txt"));
                runOnUiThread(() -> {
                    logText.setText(logs.isEmpty() ? "Waiting for AI ↔ LeviLauncher commands…" : logs);
                    bottomLine.setText(brief("screen " + (previewOverlay.getVisibility() == View.VISIBLE ? "3D" : "LIVE")
                            + " | " + width + "x" + height + " | display " + displayId()
                            + " | " + fps + " fps | AI idle"));
                });
            });
            handler.postDelayed(this, 900);
        }
    };

    private String displayId() {
        try (BufferedReader r = new BufferedReader(new FileReader(new File(getFilesDir(), "vd_id.txt")))) {
            String s = r.readLine(); return s == null ? "?" : s.trim();
        } catch (Throwable t) { return "?"; }
    }

    private void enqueueTouch(String kind, int idx, List<int[]> pts) {
        StringBuilder sb = new StringBuilder("{\"action\":\"touch\",\"kind\":\"")
                .append(kind).append("\",\"index\":").append(idx).append(",\"pointers\":[");
        for (int i = 0; i < pts.size(); i++) {
            int[] p = pts.get(i);
            if (i > 0) sb.append(',');
            sb.append('[').append(p[0]).append(',').append(p[1]).append(',').append(p[2]).append(']');
        }
        sb.append("]}");
        touchQueue.offer(sb.toString());
    }

    private void startInputClient() {
        inputThread = new Thread(() -> {
            while (!inputStopped) {
                try {
                    String cmd = touchQueue.poll(200, TimeUnit.MILLISECONDS);
                    if (cmd != null) command(cmd);
                } catch (Throwable t) { try { Thread.sleep(40); } catch (Throwable ignored) {} }
            }
        }, "levihead-input");
        inputThread.setDaemon(true); inputThread.start();
    }

    private void startVideoClient() {
        videoThread = new Thread(() -> {
            while (!videoStopped) {
                try (LocalSocket socket = new LocalSocket()) {
                    socket.connect(new LocalSocketAddress("levihead.video"));
                    try { socket.setReceiveBufferSize(2 * 1024 * 1024); } catch (Throwable ignored) {}
                    videoSocket = socket;
                    DataInputStream in = new DataInputStream(socket.getInputStream());
                    byte[] magic = new byte[4]; in.readFully(magic);
                    if (!"LHFR".equals(new String(magic, java.nio.charset.StandardCharsets.US_ASCII)))
                        throw new Exception("bad header");
                    int w = in.readInt(), h = in.readInt(), fmt = in.readInt();
                    if ((fmt != 2 && fmt != 4) || w <= 0 || h <= 0 || w > 4096 || h > 4096)
                        throw new Exception("bad size");
                    Bitmap.Config cfg = fmt == 2 ? Bitmap.Config.RGB_565 : Bitmap.Config.ARGB_8888;
                    Bitmap a = Bitmap.createBitmap(w, h, cfg), b = Bitmap.createBitmap(w, h, cfg);
                    byte[] buf = new byte[w * h * (fmt == 2 ? 2 : 4)];
                    long fpsAt = System.currentTimeMillis(); int count = 0;
                    videoActive = true;
                    while (!videoStopped) {
                        int len = in.readInt();
                        if (len <= 0 || len > buf.length) throw new Exception("bad frame");
                        in.readFully(buf, 0, len);
                        count++;
                        long now = System.currentTimeMillis();
                        if (now - fpsAt >= 1000) { fps = count; count = 0; fpsAt = now; }
                        if (uiBusy.compareAndSet(false, true)) {
                            Bitmap target = lastDisplayed == a ? b : a;
                            target.copyPixelsFromBuffer(ByteBuffer.wrap(buf));
                            lastDisplayed = target;
                            final Bitmap frame = target;
                            final int fw = w, fh = h;
                            runOnUiThread(() -> {
                                try { frameView.setImageBitmap(frame); width = fw; height = fh; }
                                finally { uiBusy.set(false); }
                            });
                        }
                    }
                } catch (Throwable t) {
                    videoActive = false;
                    try { Thread.sleep(500); } catch (Throwable ignored) {}
                }
            }
        }, "levihead-video");
        videoThread.setDaemon(true); videoThread.start();
    }

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);
        setTitle("LeviHead Terminal");

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundDrawable(gradient(PAGE_TOP, PAGE_BOTTOM));
        root.setFitsSystemWindows(true);

        // Buttons on top — no world/Launch controls.
        HorizontalScrollView topScroll = new HorizontalScrollView(this);
        topScroll.setBackgroundColor(CARD);
        LinearLayout top = new LinearLayout(this);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setPadding(dp(6), dp(5), dp(6), dp(5));
        top.addView(make("Screenshot", true, v -> command("{\"action\":\"shot\",\"path\":\"/sdcard/levihead/levihead-shot.jpg\"}")));
        top.addView(gapW(6));
        top.addView(make("3D Preview", true, v -> { loadPreview(); previewOverlay.setVisibility(View.VISIBLE); }));
        top.addView(gapW(6));
        top.addView(make("Logcat", false, v -> { logText.setText(readAll(new File(
                "/data/user/0/dev.levihead.terminal/files/command_log.txt"))); }));
        top.addView(gapW(6));
        top.addView(make("Stop Display", false, v -> {
            command("{\"action\":\"close\"}"); stopService(new Intent(this, HeadlessService.class));
        }));
        top.addView(gapW(6));
        top.addView(make("Kill Game", false, v -> workers.execute(() -> command(
                "{\"action\":\"exec\",\"command\":\"am force-stop org.levimc.launcher\"}"))));
        topScroll.addView(top, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(40)));
        root.addView(topScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(42)));

        // Game on the left, live logs always on the right.
        LinearLayout main = new LinearLayout(this);
        main.setOrientation(LinearLayout.HORIZONTAL);
        frameView = new ImageView(this);
        frameView.setScaleType(ImageView.ScaleType.FIT_CENTER);
        frameView.setBackgroundColor(PAGE_BOTTOM);
        frameView.setAdjustViewBounds(true);
        main.addView(frameView, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1f));

        ScrollView logScroll = new ScrollView(this);
        logScroll.setBackgroundDrawable(cardDrawable());
        LinearLayout logBox = new LinearLayout(this);
        logBox.setOrientation(LinearLayout.VERTICAL);
        logBox.setPadding(dp(10), dp(8), dp(10), dp(8));
        status = new TextView(this); status.setText("AI ↔ LeviLauncher"); status.setTextColor(INK);
        status.setTextSize(13); status.setMaxLines(1);
        logText = new TextView(this); logText.setTextColor(INK); logText.setTextSize(11);
        logText.setText("Waiting for commands…");
        logBox.addView(status, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        logBox.addView(gap(4));
        logBox.addView(logText, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        logScroll.addView(logBox, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        main.addView(logScroll, new LinearLayout.LayoutParams(dp(300),
                ViewGroup.LayoutParams.MATCH_PARENT));
        root.addView(main, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        bottomLine = new TextView(this); bottomLine.setTextColor(MUTED); bottomLine.setTextSize(11);
        bottomLine.setSingleLine(true);
        bottomLine.setPadding(dp(8), dp(3), dp(8), dp(3));
        root.addView(bottomLine, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(20)));

        previewOverlay = buildPreviewOverlay();
        root.addView(previewOverlay, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        setContentView(root);
        previewOverlay.setVisibility(View.GONE);
        installFrameTouch();
        hideSystemUi();
        command("{\"action\":\"close_logcat\"}");
        startService(new Intent(this, HeadlessService.class));
        handler.post(framePoll);
        handler.post(statusPoll);
        startVideoClient();
        startInputClient();
    }

    private View buildPreviewOverlay() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundDrawable(gradient(PAGE_TOP, PAGE_BOTTOM));
        box.setPadding(dp(10), dp(8), dp(10), dp(8));
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.addView(make("Home", true, v -> box.setVisibility(View.GONE)));
        head.addView(gapW(8));
        LinearLayout modes = new LinearLayout(this);
        modes.setOrientation(LinearLayout.HORIZONTAL);
        String[] names = {"Iso 3D", "GUI Slot", "6-View", "vs Live"};
        final String[] keys = {"iso", "gui", "sheet", "side"};
        for (int i = 0; i < keys.length; i++) {
            final String key = keys[i];
            Button mb = make(names[i], false, v -> { previewMode = key; loadPreview(); });
            LinearLayout.LayoutParams mlp = new LinearLayout.LayoutParams(0, dp(34), 1f);
            mlp.setMargins(dp(2), 0, dp(2), 0);
            mb.setLayoutParams(mlp);
            modes.addView(mb);
        }
        head.addView(modes, new LinearLayout.LayoutParams(0, dp(34), 1f));
        box.addView(head, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(38)));
        meta = new TextView(this); meta.setTextColor(MUTED); meta.setTextSize(11);
        box.addView(meta, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(18)));
        previewView = new ImageView(this);
        previewView.setScaleType(ImageView.ScaleType.FIT_CENTER);
        previewView.setBackgroundColor(CARD);
        box.addView(previewView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        return box;
    }

    private void loadPreview() {
        String file;
        if ("iso".equals(previewMode)) {
            file = PREVIEW + "/turntable/yaw" + String.format("%02d", previewYaw)
                    + "_p" + previewPitch + ".png";
        } else if ("side".equals(previewMode)) {
            file = PREVIEW + "/side_by_side.png";
        } else {
            file = PREVIEW + "/preview_" + previewMode + ".png";
        }
        Bitmap bmp = BitmapFactory.decodeFile(file);
        if (bmp != null) previewView.setImageBitmap(bmp);
        meta.setText("Drag to rotate 360° · yaw " + previewYaw + "/7 · pitch " + previewPitch +
                " · " + file);
    }

    private void installFrameTouch() {
        frameView.setOnTouchListener((v, event) -> {
            float scale = Math.min((float) v.getWidth() / width, (float) v.getHeight() / height);
            if (scale <= 0) return true;
            float ox = (v.getWidth() - width * scale) / 2f;
            float oy = (v.getHeight() - height * scale) / 2f;
            List<int[]> pts = new ArrayList<>();
            for (int i = 0; i < event.getPointerCount(); i++) {
                int px = (int) ((event.getX(i) - ox) / scale);
                int py = (int) ((event.getY(i) - oy) / scale);
                if (px < 0) px = 0; if (px >= width) px = width - 1;
                if (py < 0) py = 0; if (py >= height) py = height - 1;
                pts.add(new int[]{event.getPointerId(i), px, py});
            }
            int action = event.getActionMasked(), idx = event.getActionIndex();
            if (action == MotionEvent.ACTION_DOWN) enqueueTouch("down", idx, pts);
            else if (action == MotionEvent.ACTION_POINTER_DOWN) enqueueTouch("pointer_down", idx, pts);
            else if (action == MotionEvent.ACTION_MOVE) enqueueTouch("move", idx, pts);
            else if (action == MotionEvent.ACTION_POINTER_UP) enqueueTouch("pointer_up", idx, pts);
            else if (action == MotionEvent.ACTION_UP) enqueueTouch("up", idx, pts);
            else if (action == MotionEvent.ACTION_CANCEL) enqueueTouch("cancel", idx, pts);
            return true;
        });

        previewView.setOnTouchListener((v, event) -> {
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                dragging = true; dragX = event.getX(); dragY = event.getY(); return true;
            }
            if (action == MotionEvent.ACTION_MOVE && dragging) {
                float dx = event.getX() - dragX, dy = event.getY() - dragY;
                if (Math.abs(dx) > 45) {
                    previewYaw = (previewYaw + (dx > 0 ? 1 : 7)) % 8;
                    dragX = event.getX(); loadPreview();
                }
                if (Math.abs(dy) > 70) {
                    previewPitch = (previewPitch + (dy > 0 ? 1 : 2)) % 3;
                    dragY = event.getY(); loadPreview();
                }
                return true;
            }
            if (action == MotionEvent.ACTION_UP) { dragging = false; return true; }
            return true;
        });
    }

    private void hideSystemUi() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN);
    }
    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus); if (hasFocus) hideSystemUi();
    }
    @Override public void onBackPressed() {
        if (previewOverlay.getVisibility() == View.VISIBLE) previewOverlay.setVisibility(View.GONE);
        else super.onBackPressed();
    }

    private String brief(String s) { return s.length() > 90 ? s.substring(0, 90) + "…" : s; }
    private View gap(int h) {
        View v = new View(this);
        v.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(h)));
        return v;
    }
    private View gapW(int w) {
        View v = new View(this);
        v.setLayoutParams(new LinearLayout.LayoutParams(dp(w), ViewGroup.LayoutParams.MATCH_PARENT));
        return v;
    }
    private GradientDrawable gradient(int top, int bottom) {
        return new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, new int[]{top, bottom});
    }
    private GradientDrawable cardDrawable() {
        GradientDrawable g = new GradientDrawable();
        g.setColor(CARD); g.setCornerRadius(dp(12)); g.setStroke(1, Color.rgb(225, 232, 228));
        return g;
    }
    private Button make(String label, boolean accent, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(label); b.setTextSize(11); b.setAllCaps(false);
        b.setMinHeight(0); b.setPadding(dp(8), dp(4), dp(8), dp(4));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(CARD); bg.setCornerRadius(dp(10)); bg.setStroke(1, Color.rgb(225, 232, 228));
        b.setBackground(bg); b.setTextColor(accent ? ACCENT : INK);
        b.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(34)));
        b.setOnClickListener(click);
        return b;
    }

    @Override protected void onDestroy() {
        videoStopped = true; inputStopped = true; touchQueue.clear();
        try { if (inputSocket != null) inputSocket.close(); } catch (Throwable ignored) {}
        if (inputThread != null) inputThread.interrupt();
        handler.removeCallbacks(framePoll); handler.removeCallbacks(statusPoll);
        workers.shutdownNow();
        try { if (videoSocket != null) videoSocket.close(); } catch (Throwable ignored) {}
        if (videoThread != null) videoThread.interrupt();
        super.onDestroy();
    }
}
