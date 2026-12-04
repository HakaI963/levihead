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
import android.widget.EditText;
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

/** Mist-glass monitor: game on the left, compact glass control card on the right. */
public class MonitorActivity extends Activity {
    private static final int PAGE_TOP = Color.rgb(235, 241, 254);
    private static final int PAGE_BOTTOM = Color.rgb(246, 247, 252);
    private static final int CARD = Color.rgb(255, 255, 255);
    private static final int ACCENT = Color.rgb(52, 199, 123);
    private static final int ACCENT_PRESSED = Color.rgb(38, 150, 92);
    private static final int INK = Color.rgb(24, 34, 30);
    private static final int MUTED = Color.rgb(110, 126, 118);

    private TextView status, meta;
    private ImageView frameView;
    private EditText input;
    private final Handler handler = new Handler();
    private final ExecutorService decoder = Executors.newSingleThreadExecutor();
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
    private volatile int width = 1280, height = 720;
    private int frameCount = 0, fps = 0;
    private long fpsWindow = 0;

    private int dp(int value) { return (int) (value * getResources().getDisplayMetrics().density + .5f); }

    private String command(String json) {
        try (LocalSocket socket = new LocalSocket()) {
            socket.connect(new android.net.LocalSocketAddress("levihead.engine"));
            BufferedWriter out = new BufferedWriter(new OutputStreamWriter(socket.getOutputStream()));
            out.write(json); out.newLine(); out.flush();
            BufferedReader in = new BufferedReader(new InputStreamReader(socket.getInputStream()));
            String reply = in.readLine();
            return reply == null ? "no reply" : reply;
        } catch (Throwable t) { return "offline"; }
    }

    private String suExec(String command) {
        try {
            new ProcessBuilder("su", "-c", command).start();
            return "killing";
        } catch (Throwable t) { return "root failed: " + t.getMessage(); }
    }

    private String localReadAll(File f) {
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            StringBuilder b = new StringBuilder(); String line; int n = 0;
            while ((line = r.readLine()) != null && n++ < 6) b.append(line).append('\n');
            return b.toString();
        } catch (Throwable t) { return ""; }
    }

    private String localRead(File f) {
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            String line = r.readLine();
            return line == null ? "" : line;
        } catch (Throwable t) { return ""; }
    }

    private final Runnable framePoll = new Runnable() {
        @Override public void run() {
            if (videoActive) {
                meta.setText(fps + " fps raw  ·  display " + localRead(new File(getFilesDir(), "vd_id.txt"))
                        + "  ·  " + width + "x" + height);
                handler.postDelayed(this, 250);
                return;
            }
            File frame = new File(getFilesDir(), "frame.jpg");
            if (frame.exists() && frame.lastModified() != lastFrameTime) {
                lastFrameTime = frame.lastModified();
                frameCount++;
                long now = System.currentTimeMillis();
                if (now - fpsWindow >= 1000) {
                    fps = (int) (frameCount * 1000L / Math.max(1L, now - fpsWindow));
                    frameCount = 0; fpsWindow = now;
                }
                // Never queue decodes: if one is still running, drop this frame.
                if (decoding.compareAndSet(false, true)) {
                    decoder.execute(() -> {
                        try {
                            BitmapFactory.Options o = new BitmapFactory.Options();
                            o.inSampleSize = 2;
                            o.inPreferredConfig = Bitmap.Config.RGB_565;
                            Bitmap bitmap = BitmapFactory.decodeFile(frame.getAbsolutePath(), o);
                            if (bitmap != null) {
                                final Bitmap b = bitmap;
                                final int fw = b.getWidth() * 2, fh = b.getHeight() * 2;
                                runOnUiThread(() -> {
                                    frameView.setImageBitmap(b);
                                    width = fw; height = fh;
                                });
                            }
                        } catch (Throwable ignored) {
                        } finally {
                            decoding.set(false);
                        }
                    });
                }
            }
            meta.setText(fps + " fps  ·  display " + localRead(new File(getFilesDir(), "vd_id.txt"))
                    + "  ·  " + width + "x" + height);
            handler.postDelayed(this, 33);
        }
    };


    private void enqueueTouch(String kind, int index, List<int[]> pointers) {
        // Non-blocking: the UI thread must never wait on the input transport.
        StringBuilder sb = new StringBuilder("{\"action\":\"touch\",\"kind\":\"")
                .append(kind).append("\",\"index\":").append(index)
                .append(",\"pointers\":[");
        for (int i = 0; i < pointers.size(); i++) {
            int[] p = pointers.get(i);
            if (i > 0) sb.append(',');
            sb.append('[').append(p[0]).append(',').append(p[1])
                    .append(',').append(p[2]).append(']');
        }
        sb.append("]}");
        touchQueue.offer(sb.toString());
    }

    private void startInputClient() {
        inputThread = new Thread(() -> {
            while (!inputStopped) {
                try {
                    String cmd = touchQueue.poll(250, TimeUnit.MILLISECONDS);
                    if (cmd == null) continue;
                    command(cmd);
                } catch (Throwable t) {
                    try { Thread.sleep(50); } catch (Throwable ignored) {}
                }
            }
        }, "levihead-input-client");
        inputThread.setDaemon(true);
        inputThread.start();
    }

    private void startVideoClient() {
        videoThread = new Thread(() -> {
            while (!videoStopped) {
                try (LocalSocket socket = new LocalSocket()) {
                    socket.connect(new LocalSocketAddress("levihead.video"));
                    try { socket.setReceiveBufferSize(2 * 1024 * 1024); } catch (Throwable ignored) {}
                    videoSocket = socket;
                    DataInputStream in = new DataInputStream(socket.getInputStream());
                    byte[] magic = new byte[4];
                    in.readFully(magic);
                    if (!"LHFR".equals(new String(magic,
                            java.nio.charset.StandardCharsets.US_ASCII))) {
                        throw new Exception("bad video header");
                    }
                    int w = in.readInt(), h = in.readInt(), fmt = in.readInt();
                    if ((fmt != 2 && fmt != 4) || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
                        throw new Exception("bad video size " + w + "x" + h);
                    }
                    Bitmap.Config cfg = fmt == 2 ? Bitmap.Config.RGB_565 : Bitmap.Config.ARGB_8888;
                    Bitmap a = Bitmap.createBitmap(w, h, cfg);
                    Bitmap b = Bitmap.createBitmap(w, h, cfg);
                    byte[] buf = new byte[w * h * (fmt == 2 ? 2 : 4)];
                    long fpsAt = System.currentTimeMillis();
                    int count = 0;
                    videoActive = true;
                    while (!videoStopped) {
                        int len = in.readInt();
                        if (len <= 0 || len > buf.length) {
                            throw new Exception("bad frame length " + len);
                        }
                        in.readFully(buf, 0, len);
                        count++;
                        long now = System.currentTimeMillis();
                        if (now - fpsAt >= 1000) {
                            fps = count; count = 0; fpsAt = now;
                        }
                        if (uiBusy.compareAndSet(false, true)) {
                            Bitmap target = (lastDisplayed == a) ? b : a;
                            target.copyPixelsFromBuffer(ByteBuffer.wrap(buf));
                            lastDisplayed = target;
                            final Bitmap frame = target;
                            final int fw = w, fh = h;
                            runOnUiThread(() -> {
                                try {
                                    frameView.setImageBitmap(frame);
                                    width = fw; height = fh;
                                } finally {
                                    uiBusy.set(false);
                                }
                            });
                        }
                    }
                } catch (Throwable t) {
                    videoActive = false;
                    try { Thread.sleep(500); } catch (Throwable ignored) {}
                }
            }
        }, "levihead-video-client");
        videoThread.setDaemon(true);
        videoThread.start();
    }

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);
        setTitle("LeviHead");

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.HORIZONTAL);
        root.setBackgroundDrawable(gradient(PAGE_TOP, PAGE_BOTTOM));
        root.setPadding(0, 0, 0, 0);
        root.setFitsSystemWindows(true);

        LinearLayout screen = new LinearLayout(this);
        screen.setOrientation(LinearLayout.VERTICAL);
        screen.setPadding(0, 0, 0, 0);
        frameView = new ImageView(this);
        frameView.setScaleType(ImageView.ScaleType.FIT_CENTER);
        frameView.setBackgroundColor(PAGE_BOTTOM);
        screen.addView(frameView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        status = new TextView(this);
        status.setText("Ready");
        status.setTextColor(INK);
        status.setTextSize(13);
        status.setMaxLines(1);
        status.setPadding(dp(12), dp(8), dp(12), dp(2));
        meta = new TextView(this);
        meta.setTextColor(MUTED);
        meta.setTextSize(12);
        meta.setPadding(dp(12), dp(0), dp(12), dp(8));
        LinearLayout overlay = new LinearLayout(this);
        overlay.setOrientation(LinearLayout.VERTICAL);
        overlay.setBackgroundDrawable(cardDrawable());
        overlay.setPadding(dp(4), dp(2), dp(4), dp(2));
        overlay.addView(status);
        overlay.addView(meta);
        screen.addView(overlay, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(screen, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1f));

        ScrollView panel = new ScrollView(this);
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackgroundDrawable(cardDrawable());
        card.setPadding(dp(12), dp(12), dp(12), dp(12));

        input = new EditText(this);
        input.setHint("world name");
        input.setTextColor(INK);
        input.setHintTextColor(MUTED);
        input.setSingleLine(true);
        card.addView(input, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(40)));
        card.addView(gap(6));

        card.addView(primary("Launch", v -> status.setText(brief(command(
                "{\"action\":\"launch\",\"component\":\"org.levimc.launcher/.ui.activities.MainActivity\"}")))));
        card.addView(gap(8));
        card.addView(secondary("Load world", v -> {
            String name = input.getText().toString().trim();
            new Thread(() -> {
                String res = command("{\"action\":\"play\",\"world\":"
                        + org.json.JSONObject.quote(name) + "}");
                runOnUiThread(() -> status.setText(brief(res)));
            }, "levihead-load-world").start();
        }));
        card.addView(gap(8));
        card.addView(secondary("Screenshot", v -> status.setText(brief(command(
                "{\"action\":\"shot\",\"path\":\"/sdcard/levihead/levihead-shot.jpg\"}")))));
        card.addView(gap(8));
        card.addView(secondary("Stop display", v -> {
            command("{\"action\":\"close\"}");
            stopService(new Intent(this, HeadlessService.class));
            finish();
        }));
        card.addView(gap(8));
        card.addView(danger("Kill game", v -> {
            status.setText("killing game...");
            new Thread(() -> {
                suExec("am force-stop org.levimc.launcher");
                try { Thread.sleep(600); } catch (Throwable ignored) {}
                String reply = command("{\"action\":\"launch\",\"component\":"
                        + "\"org.levimc.launcher/.ui.activities.MainActivity\"}");
                runOnUiThread(() -> status.setText(brief(reply)));
            }).start();
        }));
        panel.addView(card, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(panel, new LinearLayout.LayoutParams(dp(210),
                ViewGroup.LayoutParams.MATCH_PARENT));

        final float[] down = new float[2];
        final long[] lastMove = {0};
        frameView.setOnTouchListener((v, event) -> {
            float scale = Math.min((float) v.getWidth() / width, (float) v.getHeight() / height);
            if (scale <= 0) return true;
            float ox = (v.getWidth() - width * scale) / 2f;
            float oy = (v.getHeight() - height * scale) / 2f;
            List<int[]> pointers = new ArrayList<>();
            for (int i = 0; i < event.getPointerCount(); i++) {
                int px = (int) ((event.getX(i) - ox) / scale);
                int py = (int) ((event.getY(i) - oy) / scale);
                if (px < 0) px = 0; if (px >= width) px = width - 1;
                if (py < 0) py = 0; if (py >= height) py = height - 1;
                pointers.add(new int[]{event.getPointerId(i), px, py});
            }
            int action = event.getActionMasked();
            int index = event.getActionIndex();
            if (action == MotionEvent.ACTION_DOWN) {
                enqueueTouch("down", index, pointers);
            } else if (action == MotionEvent.ACTION_POINTER_DOWN) {
                enqueueTouch("pointer_down", index, pointers);
            } else if (action == MotionEvent.ACTION_MOVE) {
                enqueueTouch("move", index, pointers);
            } else if (action == MotionEvent.ACTION_POINTER_UP) {
                enqueueTouch("pointer_up", index, pointers);
            } else if (action == MotionEvent.ACTION_UP) {
                enqueueTouch("up", index, pointers);
            } else if (action == MotionEvent.ACTION_CANCEL) {
                enqueueTouch("cancel", index, pointers);
            }
            return true;
        });

        setContentView(root);
        startService(new Intent(this, HeadlessService.class));
        handler.post(framePoll);
        startVideoClient();
        startInputClient();
    }

    private String brief(String s) { return s.length() > 64 ? s.substring(0, 64) + "…" : s; }

    private View gap(int height) {
        View v = new View(this);
        v.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(height)));
        return v;
    }

    private GradientDrawable gradient(int top, int bottom) {
        GradientDrawable g = new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM, new int[]{top, bottom});
        return g;
    }

    private GradientDrawable cardDrawable() {
        GradientDrawable g = new GradientDrawable();
        g.setColor(CARD);
        g.setCornerRadius(dp(14));
        g.setStroke(1, Color.rgb(225, 232, 228));
        return g;
    }

    private Button primary(String label, View.OnClickListener click) {
        return make(label, ACCENT, ACCENT_PRESSED, Color.WHITE, click, true);
    }

    private Button secondary(String label, View.OnClickListener click) {
        return make(label, Color.rgb(242, 246, 244), Color.rgb(220, 230, 224), INK, click, false);
    }

    private Button danger(String label, View.OnClickListener click) {
        return make(label, Color.rgb(255, 236, 236), Color.rgb(255, 214, 214),
                Color.rgb(180, 48, 48), click, false);
    }

    private Button make(String label, int color, int pressed, int text,
                        View.OnClickListener click, boolean full) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(12);
        b.setTextColor(text);
        b.setAllCaps(false);
        b.setMinHeight(dp(40));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(color);
        bg.setCornerRadius(dp(10));
        b.setBackground(bg);
        b.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(40)));
        b.setOnClickListener(v -> {
            bg.setColor(pressed);
            b.setBackground(bg);
            b.animate().scaleX(.96f).scaleY(.96f).setDuration(80).withEndAction(() ->
                    b.animate().scaleX(1f).scaleY(1f).setDuration(120).start()).start();
            b.postDelayed(() -> { bg.setColor(color); b.setBackground(bg); }, 160);
            try { click.onClick(v); } catch (Throwable t) { status.setText("error: " + t.getMessage()); }
        });
        return b;
    }

    @Override protected void onDestroy() {
        videoStopped = true;
        inputStopped = true;
        touchQueue.clear();
        try { if (inputSocket != null) inputSocket.close(); } catch (Throwable ignored) {}
        if (inputThread != null) inputThread.interrupt();
        handler.removeCallbacks(framePoll);
        decoder.shutdownNow();
        try { if (videoSocket != null) videoSocket.close(); } catch (Throwable ignored) {}
        if (videoThread != null) videoThread.interrupt();
        super.onDestroy();
    }
}
