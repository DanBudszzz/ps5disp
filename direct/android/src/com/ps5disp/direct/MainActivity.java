package com.ps5disp.direct;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Display;
import android.view.GestureDetector;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

public class MainActivity extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("ps5disp_direct");
    }

    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int DEFAULT_PORT = 47950;

    private SurfaceView mSurfaceView;
    private TextView mHudView;
    private GestureDetector mGestures;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private boolean mHudVisible = true;
    private boolean mRunning = false;

    private final Runnable mHudTick = new Runnable() {
        @Override
        public void run() {
            if (!mRunning) return;
            if (mHudVisible && mHudView != null) {
                String s = nativeGetStats();
                if (s != null) mHudView.setText(s);
            }
            mHandler.postDelayed(this, 500);
        }
    };

    private static native void nativeStart(Surface surface, String host, int port);
    private static native void nativeStop();
    private static native void nativeRequestKeyframe();
    private static native String nativeGetStats();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        selectHighestRefreshMode();

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        mSurfaceView = new SurfaceView(this);
        mSurfaceView.getHolder().addCallback(this);
        root.addView(mSurfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        mHudView = new TextView(this);
        mHudView.setTextColor(0xEEFFFFFF);
        mHudView.setBackgroundColor(0x88000000);
        mHudView.setTypeface(Typeface.MONOSPACE);
        mHudView.setTextSize(11.5f);
        mHudView.setPadding(16, 10, 16, 10);
        mHudView.setText("PS5 Direct: waiting for surface...");
        FrameLayout.LayoutParams hudLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudLp.setMargins(20, 20, 20, 20);
        root.addView(mHudView, hudLp);

        mGestures = new GestureDetector(this, new GestureDetector.SimpleOnGestureListener() {
            @Override
            public boolean onSingleTapConfirmed(MotionEvent e) {
                mHudVisible = !mHudVisible;
                mHudView.setVisibility(mHudVisible ? View.VISIBLE : View.GONE);
                return true;
            }

            @Override
            public boolean onDoubleTap(MotionEvent e) {
                nativeRequestKeyframe();
                return true;
            }

            @Override
            public boolean onDown(MotionEvent e) {
                return true;
            }
        });

        root.setOnTouchListener((v, event) -> mGestures.onTouchEvent(event));
        setContentView(root);
        enterImmersive();
    }

    private void selectHighestRefreshMode() {
        Display display = getDisplay();
        if (display == null) return;
        Display.Mode[] modes = display.getSupportedModes();
        Display.Mode best = display.getMode();
        for (Display.Mode m : modes) {
            if (m.getPhysicalWidth() == best.getPhysicalWidth() &&
                m.getPhysicalHeight() == best.getPhysicalHeight() &&
                m.getRefreshRate() > best.getRefreshRate() + 0.1f) {
                best = m;
            }
        }
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(lp);
    }

    private void enterImmersive() {
        WindowInsetsController ctrl = getWindow().getInsetsController();
        if (ctrl != null) {
            ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ctrl.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) enterImmersive();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        Surface surface = holder.getSurface();
        if (surface == null || !surface.isValid()) return;
        if (Build.VERSION.SDK_INT >= 31) {
            surface.setFrameRate(120.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS);
        }
        mRunning = true;
        nativeStart(surface, DEFAULT_HOST, DEFAULT_PORT);
        mHandler.removeCallbacks(mHudTick);
        mHandler.post(mHudTick);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (Build.VERSION.SDK_INT >= 31) {
            Surface s = holder.getSurface();
            if (s != null && s.isValid()) {
                s.setFrameRate(120.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                        Surface.CHANGE_FRAME_RATE_ALWAYS);
            }
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        mRunning = false;
        mHandler.removeCallbacks(mHudTick);
        nativeStop();
    }

    @Override
    protected void onDestroy() {
        mRunning = false;
        mHandler.removeCallbacks(mHudTick);
        nativeStop();
        super.onDestroy();
    }
}
