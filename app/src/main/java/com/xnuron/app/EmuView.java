package com.xnuron.app;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;

import java.util.HashMap;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;

/**
 * Shows the guest framebuffer exactly as the guest wrote it, or an honest "no display" notice.
 * 0.4.793: frames are fetched and converted on a worker thread at display rate (about 120 polls a second, drawn on vsync) instead of
 * on the UI thread every 40 ms, and a console scroll between two frames (a whole number of pixel rows, found by matching row hashes)
 * is animated over a few frames instead of jumping. The guest pixels are never altered, only the on-screen transition between two real frames.
 * Optional "clean" boot display: the guest text is hidden behind a neutral logo and an indeterminate bar (a real boot percentage is not known).
 */
public class EmuView extends View {
    public interface TouchListener { void onTouch(int x, int y, boolean down); }

    private static final long ANIM_MIN_MS = 55, ANIM_MAX_MS = 120;
    private float animTotal, animBase0;   // 0.4.795: chained scroll animation: cur starts animTotal rows low, the previous picture starts animBase0 rows low
    private long animMs = ANIM_MIN_MS;
    // 0.4.795: "live text" display = the kernel's own log text (the same text as the Kernel tab) drawn here with smooth scrolling
    private final java.util.ArrayList<String> live = new java.util.ArrayList<>();
    private final StringBuilder liveTail = new StringBuilder();
    private final Paint livePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private float liveScroll;      // rows, fractional: how far the drawn list is behind the newest row
    private int liveMode;

    private Bitmap cur, old;
    private ArrayBlockingQueue<Bitmap> free = new ArrayBlockingQueue<>(4);
    private int bw, bh;
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint shape = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Rect dst = new Rect();
    private boolean hasFrame;
    private String notice = "No display output";
    private TouchListener listener;

        private long animStart;
    private boolean clean, peek, running;

    private volatile Thread pump;
    private volatile boolean pumpRun;
    private volatile long frameNo = -1;

    public EmuView(Context c) {
        super(c);
        alloc(Native.fbWidth(), Native.fbHeight());
        text.setColor(Color.LTGRAY);
        text.setTextAlign(Paint.Align.CENTER);
        text.setTextSize(36f);
        setBackgroundColor(Color.BLACK);
        setOnLongClickListener(v -> { if (clean && running) { peek = !peek; invalidate(); return true; } return false; });
    }

    private void alloc(int w, int h) {
        bw = w; bh = h;
        cur = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        old = null;
        free = new ArrayBlockingQueue<>(4);
        free.offer(Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888));
        free.offer(Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888));
    }

    /** 0.4.85: the framebuffer size is a setting; call before the next run (not while the pump runs). */
    public void resize(int w, int h) {
        if (bw == w && bh == h) return;
        alloc(w, h);
        hasFrame = false;
    }
    public void setTouchListener(TouchListener l) { listener = l; }
    /** Clean boot display: logo + bar instead of the guest text while a run is active; a long press peeks at the guest screen. */
    public void setClean(boolean on) { clean = on; peek = false; invalidate(); }
    /** 0 = guest picture, 1 = clean logo + bar, 2 = live kernel text drawn here (synchronised with the Kernel tab). */
    public void setMode(int m) { liveMode = m; clean = m == 1; peek = false; invalidate(); }
    public void clearLive() { live.clear(); liveTail.setLength(0); liveScroll = 0; invalidate(); }
    public void appendLive(String t) {
        if (t == null || t.isEmpty()) return;
        liveTail.append(t);
        int nl;
        while ((nl = liveTail.indexOf("\n")) >= 0) { live.add(liveTail.substring(0, nl)); liveTail.delete(0, nl + 1); liveScroll += wrapRows(live.get(live.size() - 1)); }
        if (liveTail.length() > 4000) { live.add(liveTail.toString()); liveTail.setLength(0); }
        while (live.size() > 400) live.remove(0);
        postInvalidateOnAnimation();
    }
    private int liveCols() { livePaint.setTextSize(Math.max(18f, getWidth() / 38f)); float cw = livePaint.measureText("M"); return Math.max(20, (int) (Math.max(1, getWidth()) / Math.max(1f, cw))); }
    private int wrapRows(String l) { int cols = liveCols(); return Math.max(1, (l.length() + cols - 1) / cols); }
    public long lastFrame() { return frameNo; }

    public void clear(String message) { hasFrame = false; notice = message; if (old != null) { free.offer(old); old = null; } animTotal = 0; invalidate(); }   // 0.4.794: give the old bitmap back (dropping it starved the pump on the second start)

    /** Starts the worker that fetches frames of the machine h. */
    public void startPump(long h) {
        stopPump();
        frameNo = -1; running = true; pumpRun = true;
        final int w = bw, hgt = bh;
        Thread t = new Thread(() -> {
            int[] px = new int[w * hgt];
            long[] hPrev = null, hNew = new long[hgt];
            boolean[] uPrev = null, uNew = new boolean[hgt];
            long last = -2;
            while (pumpRun) {
                long f = Native.frame(h, px);
                if (f < 0 || f == last) { try { Thread.sleep(8); } catch (InterruptedException e) { break; } continue; }
                last = f; frameNo = f;
                rowHashes(px, w, hgt, hNew, uNew);
                int dy = hPrev == null ? 0 : scrollDy(hPrev, uPrev, hNew, uNew, hgt);
                Bitmap b;
                try { b = free.poll(100, TimeUnit.MILLISECONDS); } catch (InterruptedException e) { break; }
                if (b == null) b = Bitmap.createBitmap(w, hgt, Bitmap.Config.ARGB_8888);   // 0.4.794: never wait for a bitmap that was lost
                b.setPixels(px, 0, w, 0, 0, w, hgt);
                final Bitmap fb = b; final int fdy = dy;
                post(() -> present(fb, fdy));
                long[] th = hPrev == null ? new long[hgt] : hPrev; hPrev = hNew; hNew = th;
                boolean[] tu = uPrev == null ? new boolean[hgt] : uPrev; uPrev = uNew; uNew = tu;
                try { Thread.sleep(8); } catch (InterruptedException e) { break; }
            }
        }, "fb-pump");
        pump = t;
        t.start();
    }

    public void stopPump() {
        pumpRun = false;
        Thread t = pump; pump = null;
        if (t != null) { t.interrupt(); try { t.join(1000); } catch (InterruptedException ignored) { } }
        running = false;
        peek = false;
        postInvalidate();
    }

    private void present(Bitmap b, int dy) {
        if (b.getWidth() != bw || b.getHeight() != bh) return;
        float rem = 0f;   // how far the previous picture still has to travel when the next frame arrives
        if (animTotal > 0 && old != null) {
            float t = Math.min(1f, (SystemClock.uptimeMillis() - animStart) / (float) animMs);
            rem = animTotal * (1f - t * (2 - t));
        }
        if (old != null) free.offer(old);
        old = cur; cur = b; hasFrame = true;
        if (dy > 0) { animBase0 = rem; animTotal = dy + rem; animMs = (long) Math.min(ANIM_MAX_MS, ANIM_MIN_MS + 65f * animTotal / bh); }
        else animTotal = 0;
        animStart = SystemClock.uptimeMillis();
        postInvalidateOnAnimation();
    }

    private static void rowHashes(int[] px, int w, int h, long[] out, boolean[] uniform) {
        for (int y = 0; y < h; y++) {
            long hv = 1125899906842597L; int first = px[y * w]; boolean u = true;
            for (int x = 0, i = y * w; x < w; x++, i++) { int p = px[i]; hv = 31 * hv + p; if (p != first) u = false; }
            out[y] = hv; uniform[y] = u;
        }
    }

    /** Number of pixel rows the picture moved up between two frames (0 = no clean scroll found). old[y + dy] == new[y]. */
    private static int scrollDy(long[] ho, boolean[] uo, long[] hn, boolean[] un, int h) {
        HashMap<Long, Integer> idx = new HashMap<>();
        for (int y = 0; y < h; y++) { if (uo[y]) continue; idx.put(ho[y], idx.containsKey(ho[y]) ? -1 : y); }
        int[] votes = new int[h * 9 / 10 + 1];
        for (int y = 0; y < h; y++) {
            if (un[y]) continue;
            Integer j = idx.get(hn[y]);
            if (j != null && j > y && j - y < votes.length) votes[j - y]++;
        }
        int best = 0, bv = 2;
        for (int d = 1; d < votes.length; d++) if (votes[d] > bv) { bv = votes[d]; best = d; }
        if (best == 0) return 0;
        int match = 0, total = h - best;
        for (int y = 0; y < total; y++) if (hn[y] == ho[y + best] && un[y] == uo[y + best]) match++;
        return match * 10 >= total * 7 ? best : 0;
    }

    private void layoutRect() {
        float s = Math.min(getWidth() / (float) bw, getHeight() / (float) bh);
        int w = (int) (bw * s), h = (int) (bh * s);
        int l = (getWidth() - w) / 2, t = (getHeight() - h) / 2;
        dst.set(l, t, l + w, t + h);
    }

    @Override protected void onDraw(Canvas c) {
        layoutRect();
        if (liveMode == 2 && !peek && (running || !live.isEmpty())) { drawLive(c); return; }
        if (clean && running && !peek) { drawClean(c); return; }
        if (!hasFrame) { c.drawText(notice, getWidth() / 2f, getHeight() / 2f, text); return; }
        float t = 1f;
        if (animTotal > 0 && old != null) t = Math.min(1f, (SystemClock.uptimeMillis() - animStart) / (float) animMs);
        if (t >= 1f) { c.drawBitmap(cur, null, dst, paint); return; }
        float e = t * (2 - t);   // ease-out
        float s = dst.height() / (float) bh;
        c.save(); c.clipRect(dst);
        c.save(); c.translate(0, (animBase0 - animTotal * e) * s); c.drawBitmap(old, null, dst, paint); c.restore();   // the previous picture moves up
        c.translate(0, animTotal * (1 - e) * s); c.drawBitmap(cur, null, dst, paint);                                   // the new picture settles into place
        c.restore();
        postInvalidateOnAnimation();
    }

    private void drawLive(Canvas c) {
        c.drawColor(Color.BLACK);
        livePaint.setColor(Color.WHITE); livePaint.setTypeface(android.graphics.Typeface.MONOSPACE);
        int cols = liveCols();
        float lh = livePaint.getFontSpacing(), cw = livePaint.measureText("M");
        // glide: the list is drawn liveScroll rows too low and the offset decays quickly, so bursts of lines slide in instead of jumping
        long now = SystemClock.uptimeMillis(); float dt = Math.min(50, now - liveLast); liveLast = now;
        liveScroll *= (float) Math.exp(-dt / 55f);
        if (liveScroll < 0.01f) liveScroll = 0;
        int rows = (int) (getHeight() / lh) + 2;
        java.util.ArrayList<String> out = new java.util.ArrayList<>();
        for (int i = live.size() - 1; i >= 0 && out.size() < rows + 40; i--) {
            String l = live.get(i); int n = Math.max(1, (l.length() + cols - 1) / cols);
            for (int k = n - 1; k >= 0; k--) out.add(l.substring(k * cols, Math.min(l.length(), (k + 1) * cols)));
        }
        if (liveTail.length() > 0) { String l = liveTail.toString(); int n = Math.max(1, (l.length() + cols - 1) / cols); for (int k = 0; k < n; k++) out.add(0, l.substring(k * cols, Math.min(l.length(), (k + 1) * cols))); }
        float y = getHeight() - lh * 0.3f + liveScroll * lh;
        for (int i = 0; i < out.size() && y > -lh; i++, y -= lh) c.drawText(out.get(i), 0, y, livePaint);
        if (liveScroll > 0f) postInvalidateOnAnimation();
    }
    private long liveLast;

    /** A neutral mark (not any vendor's logo) and an indeterminate bar: the boot progress is not known, so none is faked. */
    private void drawClean(Canvas c) {
        c.drawColor(Color.BLACK);
        float cx = getWidth() / 2f, cy = getHeight() * 0.44f, r = Math.min(getWidth(), getHeight()) * 0.09f;
        shape.setColor(Color.WHITE); shape.setStyle(Paint.Style.STROKE); shape.setStrokeWidth(r * 0.16f);
        c.drawCircle(cx, cy, r, shape);
        shape.setStyle(Paint.Style.FILL); c.drawCircle(cx, cy, r * 0.38f, shape);
        float bwid = getWidth() * 0.34f, bhgt = Math.max(4f, getHeight() * 0.004f), by = getHeight() * 0.66f;
        RectF track = new RectF(cx - bwid / 2, by, cx + bwid / 2, by + bhgt);
        shape.setColor(0xFF2A2A2A); c.drawRoundRect(track, bhgt, bhgt, shape);
        float ph = (SystemClock.uptimeMillis() % 1600) / 1600f, seg = bwid * 0.28f;
        float x0 = track.left + (bwid + seg) * ph - seg;
        shape.setColor(Color.WHITE);
        c.save(); c.clipRect(track);
        c.drawRoundRect(new RectF(x0, by, x0 + seg, by + bhgt), bhgt, bhgt, shape);
        c.restore();
        postInvalidateOnAnimation();
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (!hasFrame || listener == null || (clean && running && !peek)) return super.onTouchEvent(e);
        layoutRect();
        int x = (int) ((e.getX() - dst.left) * bw / (float) Math.max(1, dst.width()));
        int y = (int) ((e.getY() - dst.top) * bh / (float) Math.max(1, dst.height()));
        x = Math.max(0, Math.min(bw - 1, x));
        y = Math.max(0, Math.min(bh - 1, y));
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_MOVE: listener.onTouch(x, y, true); return true;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: listener.onTouch(x, y, false); return true;
            default: return false;
        }
    }
}
