package org.lineageos.platform.internal;

import android.graphics.Canvas;
import android.graphics.PixelFormat;
import android.view.Surface;
import android.view.SurfaceControl;

public final class DisplayTest {
    public static void main(String[] args) throws Exception {
        SurfaceControl base = new SurfaceControl.Builder().setName("Window")
                .setBufferSize(480, 320).setFormat(PixelFormat.RGBA_8888).build();
        SurfaceControl overlay = new SurfaceControl.Builder().setName("Popup")
                .setBufferSize(180, 120).setFormat(PixelFormat.RGBA_8888).build();
        try (SurfaceControl.Transaction t = new SurfaceControl.Transaction()) {
            t.setPosition(base, 20, 20).show(base).setLayer(base, 1)
                    .setPosition(overlay, 120, 110).show(overlay).setLayer(overlay, 2).apply();
        }
        Surface window = new Surface(base);
        Surface popup = new Surface(overlay);
        Canvas front = popup.lockCanvas(null);
        front.drawColor(0xffffb345);
        popup.unlockCanvasAndPost(front);
        for (int i = 0; i < 45; i++) {
            Canvas c = window.lockCanvas(null);
            c.drawColor(0xff105268);
            c.clipRect(i * 5, 0, i * 5 + 16, 48);
            c.drawColor(0xffffffff);
            window.unlockCanvasAndPost(c);
            if (i == 5) {
                Process producer = new ProcessBuilder("/data/local/tmp/sf-platform", "producer")
                        .inheritIO().start();
                if (producer.waitFor() != 0) throw new AssertionError("producer failed");
            }
            if (i % 15 == 0) System.out.println("BLAST frame " + i);
            Thread.sleep(24);
        }
        System.out.println("BLAST frames posted");
        Thread.sleep(1500);
        for (int batch = 0; batch < 16; ++batch) {
            try (SurfaceControl.Transaction t = new SurfaceControl.Transaction()) {
                SurfaceControl[] children = new SurfaceControl[20];
                for (int i = 0; i < children.length; ++i) {
                    children[i] = new SurfaceControl.Builder().setName("Transient")
                            .setContainerLayer().setParent(base).build();
                    t.reparent(children[i], null);
                }
                t.apply();
                for (SurfaceControl child : children) child.release();
            }
            Thread.sleep(60);
        }
        System.out.println("320 transient layers released");
        popup.release();
        window.release();
        overlay.release();
        base.release();
    }
}
