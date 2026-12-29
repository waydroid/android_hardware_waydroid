package org.waydroid.cardprobe;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.hardware.DataSpace;
import android.content.pm.ActivityInfo;
import android.hardware.HardwareBuffer;
import android.hardware.display.DisplayManager;
import android.media.Image;
import android.media.ImageWriter;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.DragEvent;
import android.view.InputDevice;
import android.view.View;
import android.view.MotionEvent;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.VideoView;
import java.io.File;
import java.io.InputStream;

public class MainActivity extends Activity implements SurfaceHolder.Callback, Runnable {
    private SurfaceView video;
    private Pattern pattern;
    private VideoView movie;
    private EditText field;
    private TextView title;
    private AlertDialog dialog;
    private final Paint paint = new Paint();
    private int frame;
    private boolean dragging;

    private void event(String message) {
        Log.i("SFProbe", "task=" + getTaskId() + " frame=" + frame + " " + message);
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getSystemService(DisplayManager.class).registerDisplayListener(turns, null);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        title = new TextView(this);
        title.setTextSize(20);
        title.setOnClickListener(v -> mode(getWindow().getAttributes().alpha == 1f
                ? "alpha" : "direct"));
        root.addView(title);
        root.setOnDragListener(this::onDrag);
        field = new EditText(this);
        field.setHint("Test keyboard input");
        field.setSingleLine(true);
        field.setOnKeyListener((v, key, e) -> {
            event("key=" + key + " action=" + e.getAction());
            return false;
        });
        field.setOnFocusChangeListener((v, focus) -> event("edit focused=" + focus));
        root.addView(field);
        title.setFocusableInTouchMode(true);
        title.requestFocus();
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN);
        video = new SurfaceView(this);
        video.getHolder().addCallback(this);
        root.addView(video, new LinearLayout.LayoutParams(-1, 0, 1));
        movie = new VideoView(this);
        movie.setVisibility(VideoView.GONE);
        root.addView(movie, new LinearLayout.LayoutParams(-1, 0, 1));
        pattern = new Pattern();
        pattern.setVisibility(SurfaceView.GONE);
        root.addView(pattern, new LinearLayout.LayoutParams(-1, 0, 1));
        movie.setOnPreparedListener(player -> {
            event("video=" + player.getVideoWidth() + "x" + player.getVideoHeight());
            player.setLooping(true);
            player.start();
        });
        movie.setOnInfoListener((player, what, extra) -> {
            event("video info=" + what + "," + extra);
            return false;
        });
        movie.setOnErrorListener((player, what, extra) -> {
            event("video error=" + what + "," + extra);
            return true;
        });
        setContentView(root);
        paint.setTextSize(42);
        paint.setColor(0xffffffff);
        dialog = new AlertDialog.Builder(this).setTitle("SFProbe dialog")
                .setMessage("The frame counter should keep advancing.")
                .setPositiveButton("Dismiss", null).create();
        dialog.setOnDismissListener(d -> event("dismiss"));
        video.setOnClickListener(v -> dialog.show());
        movie.setOnClickListener(v -> dialog.show());
        mode(getIntent().getStringExtra("mode"));
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (intent.hasExtra("mode")) mode(intent.getStringExtra("mode"));
    }

    private void mode(String mode) {
        boolean playing = "video".equals(mode);
        WindowManager.LayoutParams params = getWindow().getAttributes();
        if ("secure".equals(mode)) params.flags |= WindowManager.LayoutParams.FLAG_SECURE;
        else params.flags &= ~WindowManager.LayoutParams.FLAG_SECURE;
        params.alpha = "alpha".equals(mode) ? .65f : 1f;
        getWindow().setAttributes(params);
        title.setText("SFProbe   ·   Tap here to toggle opacity");
        if (movie.getVisibility() == VideoView.VISIBLE) movie.stopPlayback();
        camera = "camera".equals(mode);
        boolean yuv = camera || "yuv".equals(mode);
        video.setVisibility(playing || yuv ? SurfaceView.GONE : SurfaceView.VISIBLE);
        pattern.setVisibility(yuv ? SurfaceView.VISIBLE : SurfaceView.GONE);
        movie.setVisibility(playing ? VideoView.VISIBLE : VideoView.GONE);
        File clip = new File(getExternalFilesDir(null), "video.mp4");
        if (playing) movie.setVideoURI(Uri.fromFile(clip));
        if (mode == null || "dialog".equals(mode)) dialog.show();
        else dialog.dismiss();
        if (mode != null && (mode.startsWith("copy") || mode.startsWith("paste"))) {
            title.postDelayed(() -> testClipboard(mode), 500);
        }
        if ("check-text".equals(mode)) {
            event("keyboard match=" + "card42".equals(field.getText().toString()));
            title.requestFocus();
            getSystemService(InputMethodManager.class)
                    .hideSoftInputFromWindow(field.getWindowToken(), 0);
        }
        dragging = "drag".equals(mode);
        viewfinder = "viewfinder".equals(mode);
        if ("portrait".equals(mode)) setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        if ("landscape".equals(mode)) setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
        if ("any".equals(mode)) setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
        if (viewfinder) title.postDelayed(this::startViewfinder, 500);
        event("mode=" + mode);
    }

    // In drag mode, a press anywhere starts a drag that other apps may accept.
    private void startDrag() {
        dragging = false;
        event("drag started=" + title.startDragAndDrop(new ClipData("SFProbe",
                new String[]{"text/plain", "image/png"},
                new ClipData.Item("dragged text", null, null, Images.PICTURE)),
                new View.DragShadowBuilder(title), null,
                View.DRAG_FLAG_GLOBAL | View.DRAG_FLAG_GLOBAL_URI_READ));
    }

    private boolean onDrag(View v, DragEvent e) {
        if (e.getAction() == DragEvent.ACTION_DRAG_ENDED) event("drag ended=" + e.getResult());
        if (e.getAction() != DragEvent.ACTION_DROP) return true;
        requestDragAndDropPermissions(e);
        event("dropped at " + e.getX() + "," + e.getY());
        describe("dropped", e.getClipData());
        return true;
    }

    private void describe(String what, ClipData clip) {
        ClipData.Item item = clip == null ? null : clip.getItemAt(0);
        event(what + " " + (item == null ? null : clip.getDescription() + " text="
                + item.getText() + " html=" + item.getHtmlText()));
        if (item == null || item.getUri() == null) return;
        try (InputStream in = getContentResolver().openInputStream(item.getUri())) {
            Bitmap image = BitmapFactory.decodeStream(in);
            event(what + " image=" + image.getWidth() + "x" + image.getHeight()
                    + " pixel=" + Integer.toHexString(image.getPixel(0, 0)));
        } catch (Exception e) {
            event(what + " image failed: " + e);
        }
    }

    // A decoder may choose RGB. Force three 4:2:0 planes to test video colour conversion.
    private final class Pattern extends SurfaceView implements SurfaceHolder.Callback, Runnable {
        private final int[][] bars = {{81, 145, 41}, {90, 54, 240}, {240, 34, 110}};
        private ImageWriter writer;
        private int sequence;

        Pattern() {
            super(MainActivity.this);
            getHolder().setFixedSize(192, 108);
            getHolder().addCallback(this);
        }

        @Override public void surfaceCreated(SurfaceHolder holder) {
            writer = new ImageWriter.Builder(holder.getSurface())
                    .setHardwareBufferFormat(HardwareBuffer.YCBCR_420_888)
                    .setDataSpace(DataSpace.DATASPACE_BT601_625)
                    .setWidthAndHeight(192, 108)
                    .setUsage(HardwareBuffer.USAGE_CPU_WRITE_OFTEN |
                            HardwareBuffer.USAGE_CPU_READ_OFTEN | HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE)
                    .build();
            sequence = 0;
            post(this);
        }

        @Override public void run() {
            Image image = writer.dequeueInputImage();
            Image.Plane[] planes = image.getPlanes();
            for (int c = 0; c < 3; c++) {
                Image.Plane p = planes[c];
                int scale = c == 0 ? 1 : 2;
                int width = image.getWidth() / scale;
                java.nio.ByteBuffer data = p.getBuffer();
                for (int y = 0; y < image.getHeight() / scale; y++) {
                    boolean stripe = Math.abs(y * scale / 2 - sequence % 54) < 2;
                    for (int x = 0; x < width; x++) {
                        int value = stripe ? (c == 0 ? 235 : 128) : bars[c][3 * x / width];
                        data.put(y * p.getRowStride() + x * p.getPixelStride(), (byte) value);
                    }
                }
            }
            image.setTimestamp(System.nanoTime());
            if (camera) markAsCamera(image);
            writer.queueInputImage(image);
            if (++sequence % 30 == 1) event("yuv=" + sequence);
            postDelayed(this, 40);
        }

        @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {}

        @Override public void surfaceDestroyed(SurfaceHolder holder) {
            removeCallbacks(this);
            writer.close();
            writer = null;
        }
    }

    private boolean camera;

    // Turned by 90 for the sensor, and fixed to the panel (8). Only the camera may set that:
    // needs "settings put global hidden_api_policy 1".
    private void markAsCamera(Image image) {
        try {
            set(image, "mTransform", 4 | 8);
            set(image, "mScalingMode", 1); // to the window
        } catch (ReflectiveOperationException e) {
            event("camera failed: " + e);
        }
    }

    private static void set(Image image, String name, int value)
            throws ReflectiveOperationException {
        java.lang.reflect.Field field = image.getClass().getDeclaredField(name);
        field.setAccessible(true);
        field.setInt(image, value);
    }

    private boolean viewfinder;

    // Two buffers in turn on a layer of its own, with a transform bit that only cameras set.
    private void startViewfinder() {
        android.view.SurfaceControl layer = new android.view.SurfaceControl.Builder()
                .setName("viewfinder").setParent(video.getSurfaceControl()).build();
        HardwareBuffer[] frames = new HardwareBuffer[2];
        for (int i = 0; i < 2; i++) {
            android.graphics.Bitmap bitmap = android.graphics.Bitmap.createBitmap(
                    video.getWidth(), video.getHeight(), android.graphics.Bitmap.Config.ARGB_8888);
            bitmap.eraseColor(i == 0 ? 0xffff00ff : 0xffff20ff);
            frames[i] = bitmap.copy(android.graphics.Bitmap.Config.HARDWARE, false)
                    .getHardwareBuffer();
        }
        title.post(new Runnable() {
            int count;
            @Override public void run() {
                try (android.view.SurfaceControl.Transaction t =
                             new android.view.SurfaceControl.Transaction()) {
                    if (!viewfinder) {
                        t.reparent(layer, null).apply();
                        return;
                    }
                    t.setBuffer(layer, frames[count % 2])
                            .setBufferTransform(layer, count++ < 6 ? 8 : 0)
                            .setLayer(layer, 10).setVisibility(layer, true).apply();
                }
                title.postDelayed(this, 50);
            }
        });
    }

    private void testClipboard(String mode) {
        ClipboardManager clipboard = getSystemService(ClipboardManager.class);
        if (!hasWindowFocus()) {
            event("clipboard missing focus");
        } else if ("copy".equals(mode)) {
            String text = "Waydroid → Lomiri 🌍 " + "x".repeat(96000);
            clipboard.setPrimaryClip(ClipData.newPlainText("SFProbe", text));
            event("clipboard copied");
        } else if ("copy-rich".equals(mode)) {
            clipboard.setPrimaryClip(new ClipData("SFProbe",
                    new String[]{"text/plain", "text/html", "image/png"},
                    new ClipData.Item("rich text", "<b>rich</b> text", null, Images.PICTURE)));
            event("clipboard copied");
        } else if ("copy-image".equals(mode)) {
            clipboard.setPrimaryClip(
                    ClipData.newUri(getContentResolver(), "SFProbe", Images.PICTURE));
            event("clipboard copied");
        } else if ("paste-rich".equals(mode)) {
            describe("clipboard", clipboard.getPrimaryClip());
        } else {
            ClipData clip = clipboard.getPrimaryClip();
            String expected = "Lomiri → Waydroid 🌍 " + "y".repeat(96000);
            event("clipboard match=" + (clip != null && clip.getItemCount() > 0
                    && expected.equals(String.valueOf(clip.getItemAt(0).getText()))));
        }
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if (e.getActionMasked() == MotionEvent.ACTION_SCROLL) {
            event("scroll=" + e.getAxisValue(MotionEvent.AXIS_HSCROLL) + ","
                    + e.getAxisValue(MotionEvent.AXIS_VSCROLL) + " at " + e.getX() + "," + e.getY());
            return true;
        }
        if (e.getActionMasked() != MotionEvent.ACTION_HOVER_MOVE) mouse(e);
        return super.dispatchGenericMotionEvent(e);
    }

    private void mouse(MotionEvent e) {
        event("mouse=" + MotionEvent.actionToString(e.getAction()) + " button="
                + e.getActionButton() + " buttons=" + e.getButtonState());
    }

    @Override public boolean dispatchTouchEvent(MotionEvent e) {
        if (dragging && e.getActionMasked() == MotionEvent.ACTION_MOVE) startDrag();
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)) {
            if (e.getActionMasked() != MotionEvent.ACTION_MOVE) mouse(e);
            // The views below treat every button as a click.
            if ((e.getButtonState() & ~MotionEvent.BUTTON_PRIMARY) != 0) return true;
        }
        if (e.getActionMasked() != MotionEvent.ACTION_MOVE) {
            event("touch=" + e.getAction() + " at " + e.getX() + "," + e.getY());
        }
        return super.dispatchTouchEvent(e);
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        event("created");
        video.postOnAnimation(this);
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {
        event("surface=" + w + "x" + h + " fieldHeight=" + field.getHeight());
    }

    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        video.removeCallbacks(this);
        event("destroyed");
    }

    @Override public void run() {
        SurfaceHolder holder = video.getHolder();
        Canvas c = holder.lockHardwareCanvas();
        try {
            c.drawColor(0xff105268);
            c.drawText("Frame " + ++frame, 24, 56, paint);
            c.drawCircle(frame % c.getWidth(), 100, 14, paint);
            c.drawRect(c.getWidth() - 24, c.getHeight() - 24, c.getWidth(), c.getHeight(), paint);
        } finally {
            holder.unlockCanvasAndPost(c);
        }
        if (frame % 60 == 1) event("posted");
        video.postOnAnimation(this);
    }

    private final DisplayManager.DisplayListener turns = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int id) {}
        @Override public void onDisplayRemoved(int id) {}
        @Override public void onDisplayChanged(int id) {
            event("mode=" + getDisplay().getMode().getPhysicalWidth() + "x"
                    + getDisplay().getMode().getPhysicalHeight()
                    + " rotation=" + getDisplay().getRotation());
        }
    };

    @Override public void onConfigurationChanged(Configuration config) {
        super.onConfigurationChanged(config);
        event("dp=" + config.screenWidthDp + "x" + config.screenHeightDp
                + " mode=" + getDisplay().getMode().getPhysicalWidth() + "x"
                + getDisplay().getMode().getPhysicalHeight() + " rotation=" + getDisplay().getRotation());
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        event("focus=" + focused);
    }

    @Override public void onDestroy() {
        getSystemService(DisplayManager.class).unregisterDisplayListener(turns);
        movie.stopPlayback();
        dialog.dismiss();
        super.onDestroy();
        event("finish=" + isFinishing());
    }
}
