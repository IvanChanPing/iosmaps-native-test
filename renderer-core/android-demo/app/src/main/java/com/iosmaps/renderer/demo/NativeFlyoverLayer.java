package com.iosmaps.renderer.demo;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.opengl.GLSurfaceView;
import android.os.Build;
import android.os.Bundle;
import android.view.MotionEvent;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * Purpose: show the bundled single Flyover tile through the verifier's two GLES passes.
 * Invocation: MapActivity creates this surface when Flyover mode is selected.
 * Contract: asset reads and HEIC decode run off the UI thread; GPU creation and draws
 * stay on this GLSurfaceView's thread. The existing map supplies pan/zoom snapshots.
 * Visual: oblique photo-textured Vegas tile with translucent vegetation triangles.
 * Verification: source review only; Android build and on-screen appearance pending.
 */
final class NativeFlyoverLayer extends GLSurfaceView {
    private static final String DIR = "flyover-vegas/";
    private final NativeMapView map;
    private final ExecutorService loader = Executors.newSingleThreadExecutor();
    private volatile Tile tile;
    private volatile String error;
    private volatile Camera camera;
    private boolean watching;
    private double anchorX, anchorY;
    private float anchorZoom;

    NativeFlyoverLayer(Context context, NativeMapView map) {
        super(context);
        this.map = map;
        setEGLContextClientVersion(3);
        setEGLConfigChooser(8, 8, 8, 8, 16, 0);
        setZOrderMediaOverlay(true);
        setRenderer(renderer);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        Bundle initial = new Bundle();
        map.saveCamera(initial);
        anchorX = initial.getDouble("map.centerX");
        anchorY = initial.getDouble("map.centerY");
        anchorZoom = initial.getFloat("map.zoom");
        // The source tile is about 31 metres across. A 512 px world unit gives
        // the same screen displacement as the map camera at its activation scale.
        camera = new Camera(0, 0, 1);
        loader.execute(() -> {
            try {
                Tile ready = load(context);
                tile = ready;
                requestRender();
            } catch (IOException | RuntimeException failure) {
                error = "Flyover asset load failed: " + failure.getMessage();
                DiagLog.log(error);
            }
        });
    }

    // Purpose: keep this mode attached to the map's actual pan/zoom controls.
    // Invocation: one UI frame while attached; no map state is read on the GL thread.
    // Contract: camera snapshots are immutable and published through a volatile field.
    // Verification: Android gesture and surface stacking still need a device check.
    private final Runnable syncCamera = new Runnable() {
        @Override public void run() {
            if (!watching) return;
            Bundle now = new Bundle();
            map.saveCamera(now);
            double x = now.getDouble("map.centerX"), y = now.getDouble("map.centerY");
            float zoom = now.getFloat("map.zoom", anchorZoom);
            Camera next = new Camera((float) ((x - anchorX) * 31),
                    (float) ((y - anchorY) * 31), zoom / anchorZoom);
            Camera old = camera;
            if (old.x != next.x || old.y != next.y || old.scale != next.scale) {
                camera = next;
                requestRender();
            }
            postOnAnimation(this);
        }
    };

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        watching = true;
        postOnAnimation(syncCamera);
    }
    @Override protected void onDetachedFromWindow() {
        watching = false;
        removeCallbacks(syncCamera);
        loader.shutdownNow();
        queueEvent(() -> renderer.release());
        super.onDetachedFromWindow();
    }
    @Override public void onPause() {
        queueEvent(() -> renderer.release());
        super.onPause();
    }
    @Override public boolean onTouchEvent(MotionEvent event) {
        // Same coordinates: both surfaces fill the same FrameLayout rectangle.
        return map.onTouchEvent(event);
    }
    String error() { return error; }

    private static byte[] read(Context context, String name) throws IOException {
        try (InputStream input = context.getAssets().open(DIR + name)) {
            ByteArrayOutputStream output = new ByteArrayOutputStream();
            byte[] chunk = new byte[8192];
            int count;
            while ((count = input.read(chunk)) != -1) output.write(chunk, 0, count);
            return output.toByteArray();
        }
    }
    private static Tile load(Context context) throws IOException {
        if (Build.VERSION.SDK_INT < 28) throw new IOException("HEIC requires Android 9 or later");
        byte[] image = read(context, "atlas-0.heic");
        Bitmap bitmap = BitmapFactory.decodeByteArray(image, 0, image.length);
        if (bitmap == null) throw new IOException("atlas-0 HEIC decode returned null");
        int width = bitmap.getWidth(), height = bitmap.getHeight();
        if (width != 512 || height != 512) throw new IOException("Unexpected atlas dimensions");
        int[] pixels = new int[width * height];
        bitmap.getPixels(pixels, 0, width, 0, 0, width, height);
        bitmap.recycle();
        byte[] rgba = new byte[pixels.length * 4];
        for (int i = 0; i < pixels.length; i++) {
            int argb = pixels[i], o = i * 4;
            rgba[o] = (byte) (argb >> 16);
            rgba[o + 1] = (byte) (argb >> 8);
            rgba[o + 2] = (byte) argb;
            rgba[o + 3] = (byte) (argb >> 24);
        }
        return new Tile(read(context, "mesh-xyz-f32le.bin"), read(context, "mesh-uv-f32le.bin"),
                read(context, "mesh-position-indices-u32le.bin"),
                read(context, "mesh-uv-indices-u32le.bin"),
                read(context, "mesh-face-materials-u32le.bin"),
                read(context, "splat-xyz-f32le.bin"), read(context, "splat-material20.bin"),
                rgba, width, height);
    }
    private static final class Camera {
        final float x, y, scale;
        Camera(float x, float y, float scale) { this.x = x; this.y = y; this.scale = scale; }
    }
    private static final class Tile {
        final byte[] xyz, uv, pi, ui, faces, splat, material, rgba;
        final int width, height;
        Tile(byte[] xyz, byte[] uv, byte[] pi, byte[] ui, byte[] faces,
             byte[] splat, byte[] material, byte[] rgba, int width, int height) {
            this.xyz = xyz; this.uv = uv; this.pi = pi; this.ui = ui; this.faces = faces;
            this.splat = splat; this.material = material; this.rgba = rgba;
            this.width = width; this.height = height;
        }
    }
    private final Renderer renderer = new Renderer();
    private final class Renderer implements GLSurfaceView.Renderer {
        private long handle;
        private int width, height;
        @Override public void onSurfaceCreated(GL10 gl, EGLConfig config) {
            System.loadLibrary("iosmaps_renderer");
            if (handle != 0) abandon(handle); // lost context owns no live GL names
            handle = 0;
        }
        @Override public void onSurfaceChanged(GL10 gl, int w, int h) {
            width = w; height = h;
            requestRender();
        }
        @Override public void onDrawFrame(GL10 gl) {
            Tile current = tile;
            if (current == null || width <= 0 || height <= 0) return;
            try {
                if (handle == 0) handle = create(current.xyz, current.uv, current.pi, current.ui,
                        current.faces, current.splat, current.material, current.rgba,
                        current.width, current.height);
                Camera c = camera;
                draw(handle, width, height, c.x, c.y, c.scale);
            } catch (RuntimeException | UnsatisfiedLinkError failure) {
                error = "Flyover rendering unavailable: " + failure.getMessage();
                DiagLog.log(error);
            }
        }
        // Purpose: release this context's names on its owning GL thread.
        // Invocation: pause and detach before GLSurfaceView stops that thread.
        // Contract: a later onSurfaceCreated recreates every GPU resource.
        void release() { if (handle != 0) { destroy(handle); handle = 0; } }
    }
    private static native long create(byte[] xyz, byte[] uv, byte[] pi, byte[] ui,
            byte[] faces, byte[] splat, byte[] material, byte[] rgba, int width, int height);
    private static native void draw(long handle, int width, int height, float x, float y, float scale);
    private static native void destroy(long handle);
    private static native void abandon(long handle);
}
