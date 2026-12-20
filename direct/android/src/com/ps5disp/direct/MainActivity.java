package com.ps5disp.direct;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;

public class MainActivity extends Activity implements SurfaceHolder.Callback, DualSenseController.Listener {
    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int DEFAULT_PORT = 47950;
    private static final String PREFS = "ps5disp_direct_prefs";

    private SharedPreferences mPrefs;
    private DualSenseController mPad;
    private final Handler mHandler = new Handler(Looper.getMainLooper());

    // Persisted settings
    private int mCodec = 1;           // 1 = HEVC, 0 = H.264
    private int mResMode = 4;         // 4 = 1080p60, 5 = 1440p60
    private int mBitrateMbps = 70;
    private boolean mAudioEnable = true;
    private boolean mRumbleEnable = true;
    private int mRumbleStrength = 100;
    private boolean mTriggersEnable = false;
    private boolean mLightbarEnable = true;
    private boolean mGyroEnable = false;
    private boolean mHudOnStart = true;
    private boolean mSmoothPacing = false;
    private boolean mHdrEnable = false;
    private boolean mFrontBuffer = false;
    private boolean mAutoConnect = false;
    private int mSelectedUserId = 0;  // 0 = Auto
    private String mPs5Ip = "192.168.1.10";

    // Runtime state
    private boolean mInStream = false;
    private boolean mQuickPanelOpen = false;
    private boolean mHudVisible = true;
    private boolean mSurfaceReady = false;
    private volatile boolean mDaemonConnected = false;
    private volatile boolean mHostInfoReady = false;
    private boolean mSetupBusy = false;
    private String mSetupStatusMsg = null;
    private boolean mHidrawAvailable = false;
    private boolean mHidrawGrabbed = false;
    private boolean mPadOnlyActive = false;
    private boolean mUsbEnabled = false;
    private long mHidTxReports = 0;
    private int mHidBatt = -1;
    private boolean mAutoConnectCanceled = false;
    private int mAutoCountdownSec = -1;
    private String mRefreshLabel = "120 Hz";
    private String mLastProfilesSig = "";
    private final List<ProfileItem> mProfiles = new ArrayList<>();

    private static final class ProfileItem {
        final int id;
        final String name;
        ProfileItem(int id, String name) { this.id = id; this.name = name; }
    }

    // Root views
    private FrameLayout mRoot;
    private FrameLayout mStreamLayer;
    private SurfaceView mSurfaceView;
    private TextView mHudView;
    private FrameLayout mQuickScrim;
    private LinearLayout mQuickPanel;
    private ScrollView mLauncherScroll;
    private LinearLayout mLauncherRoot;

    // Launcher dynamic views
    private TextView mTopLinkPill;
    private TextView mTopHzPill;
    private EditText mPs5IpEdit;
    private TextView mSendElfBtn;
    private TextView mStage1Dot, mStage1Status, mStage1Meta;
    private TextView mStage2Dot, mStage2Status, mStage2Meta;
    private TextView mStage3Dot, mStage3Status, mStage3Meta;
    private DualSenseVisualizerView mPadViz;
    private TextView mPadVizMeta;
    private TextView mStartBtn;
    private TextView mStartHint;
    private TextView mTestRumbleBtn;
    private TextView mPadAdapterBtn;
    private TextView[] mCodecBtns = new TextView[2];
    private TextView[] mResBtns = new TextView[2];
    private final int[] mBitrates = new int[]{40, 55, 65, 70, 85};
    private TextView[] mBitrateBtns = new TextView[5];
    private LinearLayout mProfileRow;

    private static final class ToggleChip {
        final View view;
        private final boolean[] state;
        private final Runnable apply;
        ToggleChip(View view, boolean[] state, Runnable apply) {
            this.view = view;
            this.state = state;
            this.apply = apply;
        }
        void setChecked(boolean v) {
            state[0] = v;
            apply.run();
        }
    }

    // Launcher dynamic views
    private ToggleChip mChipRumble, mChipTriggers, mChipLightbar, mChipGyro, mChipSmooth, mChipFb;
    private LinearLayout mLauncherRumbleRow, mQpRumbleRow;
    private SeekBar mLauncherRumbleSeek, mQpRumbleSeek;
    private TextView mLauncherRumblePct, mQpRumblePct;
    private boolean mUpdatingRumbleSeek = false;

    // Quick panel dynamic views
    private TextView mQpStatsLine;
    private TextView mQpHudBtn, mQpRumbleBtn, mQpTrigBtn, mQpLightBtn, mQpGyroBtn, mQpSmoothBtn, mQpFbBtn;
    private TextView[] mQpBrBtns = new TextView[3];
    private final int[] mQpBrVals = new int[]{40, 60, 70};

    private long mLastBackPressMs = 0;
    private OnBackInvokedCallback mBackCallback;

    private final Runnable mPollTick = new Runnable() {
        @Override
        public void run() {
            pollTelemetry();
            mHandler.postDelayed(this, 450);
        }
    };

    private final Runnable mAutoTick = new Runnable() {
        @Override
        public void run() {
            if (mInStream || !mAutoConnect || mAutoConnectCanceled) {
                mAutoCountdownSec = -1;
                return;
            }
            if (!mDaemonConnected || !mHostInfoReady) {
                mAutoCountdownSec = -1;
                return;
            }
            if (mAutoCountdownSec > 0) {
                mStartBtn.setText("Starting Display in " + mAutoCountdownSec + "s... (Tap to Start)");
                mStartHint.setText("Auto-Connect armed — toggle off to stay on preflight deck.");
                mAutoCountdownSec--;
                mHandler.postDelayed(this, 1000);
            } else {
                enterStreamMode();
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mPrefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        loadPrefs();

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
        }
        selectHighestRefreshMode();

        mPad = new DualSenseController(this, this);
        mPad.setRumbleEnabled(mRumbleEnable);
        mPad.setRumbleStrength(mRumbleStrength);
        mPad.setLightbarEnabled(mLightbarEnable);
        mPad.setGyroEnabled(mGyroEnable);

        DirectBridge.setPadOutputListener((heavy, light, r, g, b) -> {
            if (mPad != null) mPad.applyPadOutput(heavy, light, r, g, b);
        });
        DirectBridge.nativeInit(DEFAULT_HOST, DEFAULT_PORT);
        DirectBridge.nativeSetSmoothPacing(mSmoothPacing);
        DirectBridge.nativeSetFrontBuffer(mFrontBuffer);

        buildUi();
        registerBackHandler();
        mPad.start();
        updateControllerUi();
        mHandler.post(mPollTick);
    }

    private void loadPrefs() {
        mCodec = mPrefs.getInt("codec", 1);
        mResMode = mPrefs.getInt("res_mode", 4);
        mBitrateMbps = mPrefs.getInt("bitrate_mbps", 70);
        if (mBitrateMbps > 85 || mBitrateMbps < 40) mBitrateMbps = 70;
        mAudioEnable = mPrefs.getBoolean("audio_enable", true);
        mRumbleEnable = mPrefs.getBoolean("rumble_enable", true);
        mRumbleStrength = Math.max(0, Math.min(100, mPrefs.getInt("rumble_strength", 100)));
        mTriggersEnable = mPrefs.getBoolean("triggers_enable", false);
        mLightbarEnable = mPrefs.getBoolean("lightbar_enable", true);
        mGyroEnable = mPrefs.getBoolean("gyro_enable", false);
        mHudOnStart = mPrefs.getBoolean("hud_on_start", true);
        mSmoothPacing = mPrefs.getBoolean("smooth_pacing", false);
        mHdrEnable = mPrefs.getBoolean("hdr_enable", false);
        mFrontBuffer = mPrefs.getBoolean("front_buffer", false);
        mAutoConnect = mPrefs.getBoolean("auto_connect", false);
        mSelectedUserId = mPrefs.getInt("user_id", 0);
        mPs5Ip = mPrefs.getString("ps5_ip", "192.168.1.10");
        if (mPs5Ip == null || mPs5Ip.trim().isEmpty()) mPs5Ip = "192.168.1.10";
        if (mPrefs.getInt("opt_rev", 0) < 1) {
            mSmoothPacing = false;
            mFrontBuffer = false;
            if (mBitrateMbps > 70) mBitrateMbps = 70;
            mPrefs.edit()
                .putBoolean("smooth_pacing", mSmoothPacing)
                .putBoolean("front_buffer", mFrontBuffer)
                .putInt("bitrate_mbps", mBitrateMbps)
                .putInt("opt_rev", 1)
                .apply();
        }
    }

    private void savePrefs() {
        mPrefs.edit()
                .putInt("codec", mCodec)
                .putInt("res_mode", mResMode)
                .putInt("bitrate_mbps", mBitrateMbps)
                .putBoolean("audio_enable", mAudioEnable)
                .putBoolean("rumble_enable", mRumbleEnable)
                .putInt("rumble_strength", mRumbleStrength)
                .putBoolean("triggers_enable", mTriggersEnable)
                .putBoolean("lightbar_enable", mLightbarEnable)
                .putBoolean("gyro_enable", mGyroEnable)
                .putBoolean("hud_on_start", mHudOnStart)
                .putBoolean("smooth_pacing", mSmoothPacing)
                .putBoolean("hdr_enable", mHdrEnable)
                .putBoolean("front_buffer", mFrontBuffer)
                .putBoolean("auto_connect", mAutoConnect)
                .putInt("user_id", mSelectedUserId)
                .putString("ps5_ip", mPs5Ip)
                .apply();
    }

    private void registerBackHandler() {
        if (Build.VERSION.SDK_INT >= 33) {
            mBackCallback = this::handleBackAction;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, mBackCallback);
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (!handleBackAction()) {
            super.onBackPressed();
        }
    }

    private boolean handleBackAction() {
        if (mInStream) {
            setQuickPanelOpen(!mQuickPanelOpen);
            return true;
        }
        finish();
        return true;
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
        mRefreshLabel = Math.round(best.getRefreshRate()) + " Hz";
    }

    private void applySystemBars(boolean immersive) {
        WindowInsetsController ctrl = getWindow().getInsetsController();
        if (ctrl == null) return;
        if (immersive) {
            ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ctrl.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        } else {
            ctrl.show(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ctrl.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_DEFAULT);
        }
    }

    private void buildUi() {
        mRoot = new FrameLayout(this);
        mRoot.setBackgroundColor(Theme.MIDNIGHT_GROUND);

        // Layer 1: Full-bleed stream SurfaceView + HUD + Quick Panel
        buildStreamLayer();
        mRoot.addView(mStreamLayer, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Layer 2: Broadcast Preflight Launcher Deck
        buildLauncherLayer();
        mRoot.addView(mLauncherScroll, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        mStreamLayer.setVisibility(View.GONE);
        mLauncherScroll.setVisibility(View.VISIBLE);

        // Edge-to-edge WindowInsets for Launcher
        mLauncherScroll.setOnApplyWindowInsetsListener((v, insets) -> {
            var bars = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return insets;
        });

        setContentView(mRoot);
        if (mLauncherRoot != null) mLauncherRoot.requestFocus();
        applySystemBars(false);
    }

    private void buildLauncherLayer() {
        mLauncherScroll = new ScrollView(this);
        mLauncherScroll.setFillViewport(true);
        mLauncherScroll.setBackgroundColor(Theme.MIDNIGHT_GROUND);

        mLauncherRoot = new LinearLayout(this);
        mLauncherRoot.setOrientation(LinearLayout.VERTICAL);
        mLauncherRoot.setFocusable(true);
        mLauncherRoot.setFocusableInTouchMode(true);
        int padH = Theme.dp(this, 18);
        int padV = Theme.dp(this, 6);
        mLauncherRoot.setPadding(padH, padV, padH, padV);

        // 1. Compact Top Bar
        LinearLayout topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        topBar.setBackground(Theme.box(Theme.SLATE_SURFACE, Theme.RULE_HAIRLINE,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 6)));
        topBar.setPadding(Theme.dp(this, 14), Theme.dp(this, 6), Theme.dp(this, 10), Theme.dp(this, 6));

        TextView brand = new TextView(this);
        brand.setText("ps5disp");
        brand.setTextColor(Theme.CHALK_INK);
        brand.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20f);
        brand.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        brand.setLetterSpacing(-0.025f);
        topBar.addView(brand);

        TextView modeSub = new TextView(this);
        modeSub.setText("Direct USB-C");
        modeSub.setTextColor(Theme.COOL_MUTED);
        modeSub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        subLp.leftMargin = Theme.dp(this, 10);
        topBar.addView(modeSub, subLp);

        View spacer = new View(this);
        topBar.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        TextView ipLabel = new TextView(this);
        ipLabel.setText("PS5 IP");
        ipLabel.setTextColor(Theme.COOL_MUTED);
        ipLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        ipLabel.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        LinearLayout.LayoutParams iplLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        iplLp.rightMargin = Theme.dp(this, 6);
        topBar.addView(ipLabel, iplLp);

        mPs5IpEdit = new EditText(this);
        mPs5IpEdit.setText(mPs5Ip);
        mPs5IpEdit.setHint("192.168.1.10");
        mPs5IpEdit.setHintTextColor(Theme.COOL_DIM);
        mPs5IpEdit.setTextColor(Theme.CHALK_INK);
        mPs5IpEdit.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        Theme.styleMono(mPs5IpEdit);
        mPs5IpEdit.setSingleLine(true);
        mPs5IpEdit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        mPs5IpEdit.setImeOptions(EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI);
        mPs5IpEdit.setGravity(Gravity.CENTER_VERTICAL);
        mPs5IpEdit.setPadding(Theme.dp(this, 10), 0, Theme.dp(this, 10), 0);
        mPs5IpEdit.setBackground(Theme.box(Theme.MIDNIGHT_GROUND, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        mPs5IpEdit.setOnEditorActionListener((v, actionId, ev) -> {
            if (actionId == EditorInfo.IME_ACTION_DONE) {
                commitPs5IpFromField();
                hideKeyboard(v);
                if (mLauncherRoot != null) mLauncherRoot.requestFocus();
                return true;
            }
            return false;
        });
        mPs5IpEdit.setOnFocusChangeListener((v, hasFocus) -> {
            if (!hasFocus) commitPs5IpFromField();
        });
        LinearLayout.LayoutParams ipLp = new LinearLayout.LayoutParams(
                Theme.dp(this, 138), Theme.dp(this, 48));
        ipLp.rightMargin = Theme.dp(this, 8);
        topBar.addView(mPs5IpEdit, ipLp);

        mSendElfBtn = makeSecondaryButton("Send ELF");
        mSendElfBtn.setOnClickListener(v -> startSendElfOnly());
        LinearLayout.LayoutParams elfLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, Theme.dp(this, 48));
        elfLp.rightMargin = Theme.dp(this, 8);
        topBar.addView(mSendElfBtn, elfLp);

        mTopHzPill = new TextView(this);
        mTopHzPill.setText(mRefreshLabel);
        Theme.stylePill(this, mTopHzPill, Theme.SLATE_CONTROL, Theme.RULE_STRONG, Theme.CHALK_INK);
        Theme.styleMono(mTopHzPill);
        LinearLayout.LayoutParams hzLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hzLp.rightMargin = Theme.dp(this, 8);
        topBar.addView(mTopHzPill, hzLp);

        mTopLinkPill = new TextView(this);
        mTopLinkPill.setText("Waiting for USB");
        Theme.stylePill(this, mTopLinkPill, Theme.AMBER_TINT, Theme.NIGHT_AMBER, Theme.AMBER_INK);
        LinearLayout.LayoutParams pillLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        pillLp.rightMargin = Theme.dp(this, 10);
        topBar.addView(mTopLinkPill, pillLp);

        TextView refreshBtn = makeSecondaryButton("Refresh");
        refreshBtn.setOnClickListener(v -> {
            mPad.scanDevices();
            DirectBridge.nativeQueryHostInfo();
            pollTelemetry();
        });
        topBar.addView(refreshBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, Theme.dp(this, 48)));

        mLauncherRoot.addView(topBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 2. 3-Stage Horizontal Broadcast Preflight Strip
        LinearLayout strip = new LinearLayout(this);
        strip.setOrientation(LinearLayout.HORIZONTAL);
        strip.setGravity(Gravity.CENTER_VERTICAL);
        strip.setBackground(Theme.box(Theme.SLATE_SURFACE, Theme.RULE_HAIRLINE,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 6)));
        strip.setPadding(Theme.dp(this, 14), Theme.dp(this, 9), Theme.dp(this, 14), Theme.dp(this, 9));
        LinearLayout.LayoutParams stripLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        stripLp.topMargin = Theme.dp(this, 8);

        mStage1Dot = new TextView(this);
        mStage1Status = new TextView(this);
        mStage1Meta = new TextView(this);
        strip.addView(buildStageCell("PS5 Console", mStage1Dot, mStage1Status, mStage1Meta),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        strip.addView(buildStageLink());

        mStage2Dot = new TextView(this);
        mStage2Status = new TextView(this);
        mStage2Meta = new TextView(this);
        strip.addView(buildStageCell("USB-C Link", mStage2Dot, mStage2Status, mStage2Meta),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        strip.addView(buildStageLink());

        mStage3Dot = new TextView(this);
        mStage3Status = new TextView(this);
        mStage3Meta = new TextView(this);
        strip.addView(buildStageCell("DualSense & Panel", mStage3Dot, mStage3Status, mStage3Meta),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        mLauncherRoot.addView(strip, stripLp);

        // 3. Lower 2-Column Workspace (56% / 44%)
        LinearLayout cols = new LinearLayout(this);
        cols.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams colsLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        colsLp.topMargin = Theme.dp(this, 8);

        // Left column: Live DualSense Visualizer + Launch Controls
        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);
        left.setBackground(Theme.box(Theme.SLATE_SURFACE, Theme.RULE_HAIRLINE,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 6)));
        left.setPadding(Theme.dp(this, 14), Theme.dp(this, 12), Theme.dp(this, 14), Theme.dp(this, 12));

        LinearLayout leftHdr = new LinearLayout(this);
        leftHdr.setOrientation(LinearLayout.HORIZONTAL);
        leftHdr.setGravity(Gravity.CENTER_VERTICAL);
        TextView leftTitle = makeHeading("Controller Check & Launch");
        leftHdr.addView(leftTitle, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        mPadVizMeta = new TextView(this);
        mPadVizMeta.setTextColor(Theme.COOL_MUTED);
        mPadVizMeta.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        Theme.styleMono(mPadVizMeta);
        mPadVizMeta.setText("No pad");
        leftHdr.addView(mPadVizMeta);
        left.addView(leftHdr);

        mPadViz = new DualSenseVisualizerView(this);
        mPadViz.setMinimumHeight(Theme.dp(this, 160));
        LinearLayout.LayoutParams vizLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        vizLp.topMargin = Theme.dp(this, 6);
        vizLp.bottomMargin = Theme.dp(this, 8);
        left.addView(mPadViz, vizLp);

        // Rumble Strength slider row
        mLauncherRumbleRow = new LinearLayout(this);
        mLauncherRumbleRow.setOrientation(LinearLayout.HORIZONTAL);
        mLauncherRumbleRow.setGravity(Gravity.CENTER_VERTICAL);
        mLauncherRumbleRow.setBackground(Theme.box(Theme.SLATE_CONTROL, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        mLauncherRumbleRow.setPadding(Theme.dp(this, 12), 0, Theme.dp(this, 12), 0);
        TextView rsLabel = new TextView(this);
        rsLabel.setText("Rumble Strength");
        rsLabel.setTextColor(Theme.COOL_MUTED);
        rsLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        rsLabel.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        mLauncherRumbleRow.addView(rsLabel);
        mLauncherRumbleSeek = makeRumbleSeekBar();
        LinearLayout.LayoutParams rskLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        rskLp.leftMargin = Theme.dp(this, 10);
        rskLp.rightMargin = Theme.dp(this, 8);
        mLauncherRumbleRow.addView(mLauncherRumbleSeek, rskLp);
        mLauncherRumblePct = new TextView(this);
        mLauncherRumblePct.setText(mRumbleStrength + "%");
        mLauncherRumblePct.setTextColor(Theme.CHALK_INK);
        mLauncherRumblePct.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        mLauncherRumblePct.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        mLauncherRumblePct.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        Theme.styleMono(mLauncherRumblePct);
        mLauncherRumbleRow.addView(mLauncherRumblePct, new LinearLayout.LayoutParams(
                Theme.dp(this, 44), ViewGroup.LayoutParams.WRAP_CONTENT));
        LinearLayout.LayoutParams rsrLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 44));
        rsrLp.bottomMargin = Theme.dp(this, 8);
        left.addView(mLauncherRumbleRow, rsrLp);

        // Action row: Test Rumble + Pad Adapter + Auto-Connect toggle chip
        LinearLayout actRow = new LinearLayout(this);
        actRow.setOrientation(LinearLayout.HORIZONTAL);
        actRow.setGravity(Gravity.CENTER_VERTICAL);

        mTestRumbleBtn = makeSecondaryButton("Test Rumble");
        mTestRumbleBtn.setOnClickListener(v -> {
            if (mHidrawAvailable && mDaemonConnected) {
                boolean active = (mInStream && !mQuickPanelOpen) || mPadOnlyActive;
                boolean fwd = active && mHidrawAvailable;
                DirectBridge.nativeTriggerTestRumble(fwd, mRumbleEnable, mLightbarEnable,
                        mTriggersEnable, mGyroEnable, fwd, mRumbleStrength);
            } else {
                mPad.testRumblePulse();
            }
        });
        LinearLayout.LayoutParams rmbLp = new LinearLayout.LayoutParams(
                0, Theme.dp(this, 48), 1f);
        rmbLp.rightMargin = Theme.dp(this, 8);
        actRow.addView(mTestRumbleBtn, rmbLp);

        mPadAdapterBtn = makeSecondaryButton("Pad Adapter");
        mPadAdapterBtn.setOnClickListener(v -> togglePadOnlyAdapter());
        LinearLayout.LayoutParams paLp = new LinearLayout.LayoutParams(
                0, Theme.dp(this, 48), 1f);
        paLp.rightMargin = Theme.dp(this, 8);
        actRow.addView(mPadAdapterBtn, paLp);

        View autoChip = makeToggleChip("Auto-Connect", mAutoConnect, checked -> {
            mAutoConnect = checked;
            mAutoConnectCanceled = false;
            savePrefs();
            if (checked && mDaemonConnected && mHostInfoReady && !mInStream) {
                mAutoCountdownSec = 2;
                mHandler.removeCallbacks(mAutoTick);
                mHandler.post(mAutoTick);
            } else {
                mAutoCountdownSec = -1;
                mHandler.removeCallbacks(mAutoTick);
                refreshStartButtonState();
            }
        });
        actRow.addView(autoChip, new LinearLayout.LayoutParams(
                0, Theme.dp(this, 48), 1f));

        left.addView(actRow);

        mStartBtn = new TextView(this);
        mStartBtn.setText("One-Click Setup & Start");
        mStartBtn.setGravity(Gravity.CENTER);
        mStartBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15.5f);
        mStartBtn.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        mStartBtn.setTextColor(Theme.MIDNIGHT_GROUND);
        mStartBtn.setBackground(Theme.primaryButtonBg(this));
        mStartBtn.setFocusable(true);
        mStartBtn.setOnClickListener(v -> {
            if (mSetupBusy) return;
            if (mDaemonConnected && mHostInfoReady) {
                enterStreamMode();
            } else {
                startOneClickSetup();
            }
        });
        LinearLayout.LayoutParams startLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 48));
        startLp.topMargin = Theme.dp(this, 10);
        left.addView(mStartBtn, startLp);

        mStartHint = new TextView(this);
        mStartHint.setTextColor(Theme.COOL_MUTED);
        mStartHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        mStartHint.setText("Back gesture or 3-finger tap opens Quick Panel while streaming.");
        LinearLayout.LayoutParams hintLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hintLp.topMargin = Theme.dp(this, 6);
        left.addView(mStartHint, hintLp);

        LinearLayout.LayoutParams leftLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 56f);
        leftLp.rightMargin = Theme.dp(this, 12);
        cols.addView(left, leftLp);

        // Right column: Inline Display & Input Presets
        LinearLayout right = new LinearLayout(this);
        right.setOrientation(LinearLayout.VERTICAL);
        right.setBackground(Theme.box(Theme.SLATE_SURFACE, Theme.RULE_HAIRLINE,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 6)));
        right.setPadding(Theme.dp(this, 14), Theme.dp(this, 9), Theme.dp(this, 14), Theme.dp(this, 9));

        right.addView(makeHeading("Display & Input Settings"));

        // Codec
        right.addView(makeFieldLabel("Video Codec"));
        LinearLayout codecSeg = makeSegContainer();
        mCodecBtns[0] = makeSegButton("HEVC", () -> { mCodec = 1; savePrefs(); refreshSegs(); });
        mCodecBtns[1] = makeSegButton("H.264", () -> { mCodec = 0; savePrefs(); refreshSegs(); });
        codecSeg.addView(mCodecBtns[0], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        codecSeg.addView(mCodecBtns[1], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        right.addView(codecSeg);

        // Resolution
        right.addView(makeFieldLabel("Resolution & Frame Rate"));
        LinearLayout resSeg = makeSegContainer();
        mResBtns[0] = makeSegButton("1080p60", () -> { mResMode = 4; savePrefs(); refreshSegs(); });
        mResBtns[1] = makeSegButton("1440p60", () -> { mResMode = 5; savePrefs(); refreshSegs(); });
        resSeg.addView(mResBtns[0], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        resSeg.addView(mResBtns[1], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        right.addView(resSeg);

        TextView resNote = new TextView(this);
        resNote.setText("1440p TV-less requires an HDMI EDID dummy plug.");
        resNote.setTextColor(Theme.COOL_DIM);
        resNote.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        LinearLayout.LayoutParams rnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rnLp.topMargin = Theme.dp(this, 4);
        right.addView(resNote, rnLp);

        // Bitrate
        right.addView(makeFieldLabel("Target Bitrate (Mbps)"));
        LinearLayout brSeg = makeSegContainer();
        for (int i = 0; i < mBitrates.length; ++i) {
            final int val = mBitrates[i];
            mBitrateBtns[i] = makeSegButton(String.valueOf(val), () -> {
                mBitrateMbps = val;
                savePrefs();
                refreshSegs();
            });
            Theme.styleMono(mBitrateBtns[i]);
            brSeg.addView(mBitrateBtns[i], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        }
        right.addView(brSeg);

        TextView brNote = new TextView(this);
        brNote.setText("70 Mbps max recommended for zero-stutter Snapdragon 7s Gen 2 decode.");
        brNote.setTextColor(Theme.COOL_DIM);
        brNote.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        LinearLayout.LayoutParams bnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        bnLp.topMargin = Theme.dp(this, 4);
        right.addView(brNote, bnLp);

        // 3x3 compact high-contrast toggle chip grid (keeps all controls >=44dp & above fold)
        right.addView(makeFieldLabel("Audio & Haptics"));
        LinearLayout togRow1 = new LinearLayout(this);
        togRow1.setOrientation(LinearLayout.HORIZONTAL);
        mChipRumble = makeToggleChipObj("Rumble", mRumbleEnable, c -> {
            mRumbleEnable = c;
            mPad.setRumbleEnabled(c);
            savePrefs();
            pushDaemonCfg();
            syncRumbleSliderUi();
            refreshQuickPanelState();
        });
        mChipTriggers = makeToggleChipObj("Triggers", mTriggersEnable, c -> {
            mTriggersEnable = c;
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        mChipLightbar = makeToggleChipObj("Lightbar", mLightbarEnable, c -> {
            mLightbarEnable = c;
            mPad.setLightbarEnabled(c);
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        togRow1.addView(mChipRumble.view, chipTriLp(0));
        togRow1.addView(mChipTriggers.view, chipTriLp(1));
        togRow1.addView(mChipLightbar.view, chipTriLp(2));
        right.addView(togRow1);

        LinearLayout togRow2 = new LinearLayout(this);
        togRow2.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams tr2Lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tr2Lp.topMargin = Theme.dp(this, 6);
        mChipGyro = makeToggleChipObj("Gyro", mGyroEnable, c -> {
            mGyroEnable = c;
            mPad.setGyroEnabled(c);
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        togRow2.addView(makeToggleChip("Audio", mAudioEnable, c -> {
            mAudioEnable = c; savePrefs();
        }), chipTriLp(0));
        togRow2.addView(mChipGyro.view, chipTriLp(1));
        togRow2.addView(makeToggleChip("HUD", mHudOnStart, c -> {
            mHudOnStart = c; savePrefs();
        }), chipTriLp(2));
        right.addView(togRow2, tr2Lp);

        LinearLayout togRow3 = new LinearLayout(this);
        togRow3.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams tr3Lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tr3Lp.topMargin = Theme.dp(this, 6);
        mChipSmooth = makeToggleChipObj("Smooth", mSmoothPacing, c -> {
            mSmoothPacing = c;
            DirectBridge.nativeSetSmoothPacing(c);
            savePrefs();
            refreshQuickPanelState();
        });
        mChipFb = makeToggleChipObj("Front-Buf", mFrontBuffer, c -> {
            mFrontBuffer = c;
            DirectBridge.nativeSetFrontBuffer(c);
            savePrefs();
            refreshQuickPanelState();
        });
        togRow3.addView(mChipSmooth.view, chipTriLp(0));
        togRow3.addView(makeToggleChip("HDR10", mHdrEnable, c -> {
            mHdrEnable = c;
            savePrefs();
        }), chipTriLp(1));
        togRow3.addView(mChipFb.view, chipTriLp(2));
        right.addView(togRow3, tr3Lp);

        syncRumbleSliderUi();

        // PS5 Profile row
        right.addView(makeFieldLabel("PS5 Controller Profile"));
        HorizontalScrollView profScroll = new HorizontalScrollView(this);
        profScroll.setHorizontalScrollBarEnabled(false);
        mProfileRow = new LinearLayout(this);
        mProfileRow.setOrientation(LinearLayout.HORIZONTAL);
        profScroll.addView(mProfileRow);
        right.addView(profScroll);
        rebuildProfileChips();

        LinearLayout.LayoutParams rightLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 44f);
        cols.addView(right, rightLp);

        mLauncherRoot.addView(cols, colsLp);
        mLauncherScroll.addView(mLauncherRoot, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        refreshSegs();
    }

    private LinearLayout buildStageCell(String title, TextView dot, TextView status, TextView meta) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);

        dot.setText("");
        int dsz = Theme.dp(this, 10);
        dot.setBackground(Theme.box(Theme.NIGHT_AMBER, 0, 0, dsz / 2f));
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(dsz, dsz);
        dlp.rightMargin = Theme.dp(this, 8);
        head.addView(dot, dlp);

        TextView t = new TextView(this);
        t.setText(title);
        t.setTextColor(Theme.CHALK_INK);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f);
        t.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        head.addView(t);
        box.addView(head);

        status.setText("Checking...");
        status.setTextColor(Theme.AMBER_INK);
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        status.setSingleLine(true);
        status.setEllipsize(TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        slp.topMargin = Theme.dp(this, 3);
        box.addView(status, slp);

        meta.setText("--");
        meta.setTextColor(Theme.COOL_MUTED);
        meta.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        meta.setSingleLine(true);
        meta.setEllipsize(TextUtils.TruncateAt.END);
        Theme.styleMono(meta);
        LinearLayout.LayoutParams mlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        mlp.topMargin = Theme.dp(this, 2);
        box.addView(meta, mlp);

        return box;
    }

    private View buildStageLink() {
        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.HORIZONTAL);
        wrap.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams wlp = new LinearLayout.LayoutParams(
                Theme.dp(this, 32), Theme.dp(this, 20));
        wlp.leftMargin = Theme.dp(this, 6);
        wlp.rightMargin = Theme.dp(this, 6);
        wrap.setLayoutParams(wlp);
        View line = new View(this);
        line.setBackgroundColor(Theme.RULE_STRONG);
        wrap.addView(line, new LinearLayout.LayoutParams(
                Theme.dp(this, 22), Math.max(2, Theme.dp(this, 2))));
        return wrap;
    }

    private TextView makeHeading(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(Theme.CHALK_INK);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15.5f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        tv.setLetterSpacing(-0.012f);
        return tv;
    }

    private TextView makeFieldLabel(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(Theme.COOL_MUTED);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = Theme.dp(this, 6);
        lp.bottomMargin = Theme.dp(this, 3);
        tv.setLayoutParams(lp);
        return tv;
    }

    private LinearLayout makeSegContainer() {
        LinearLayout ll = new LinearLayout(this);
        ll.setOrientation(LinearLayout.HORIZONTAL);
        ll.setBackground(Theme.box(Theme.MIDNIGHT_GROUND, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        ll.setPadding(Theme.dp(this, 3), Theme.dp(this, 3), Theme.dp(this, 3), Theme.dp(this, 3));
        return ll;
    }

    private TextView makeSegButton(String label, Runnable onClick) {
        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setGravity(Gravity.CENTER);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        tv.setTextColor(Theme.CHALK_INK);
        tv.setFocusable(true);
        tv.setOnClickListener(v -> onClick.run());
        return tv;
    }

    private TextView makeSecondaryButton(String label) {
        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setGravity(Gravity.CENTER);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        tv.setTextColor(Theme.CHALK_INK);
        tv.setBackground(Theme.secondaryButtonBg(this));
        tv.setPadding(Theme.dp(this, 14), 0, Theme.dp(this, 14), 0);
        tv.setMinHeight(Theme.dp(this, 48));
        tv.setFocusable(true);
        return tv;
    }

    private interface BoolConsumer { void accept(boolean v); }

    private LinearLayout.LayoutParams chipLeftLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f);
        lp.rightMargin = Theme.dp(this, 6);
        return lp;
    }

    private LinearLayout.LayoutParams chipRightLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f);
        lp.leftMargin = Theme.dp(this, 2);
        return lp;
    }

    private LinearLayout.LayoutParams chipTriLp(int pos) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f);
        if (pos == 0) lp.rightMargin = Theme.dp(this, 3);
        else if (pos == 1) {
            lp.leftMargin = Theme.dp(this, 2);
            lp.rightMargin = Theme.dp(this, 2);
        } else {
            lp.leftMargin = Theme.dp(this, 3);
        }
        return lp;
    }

    private SeekBar makeRumbleSeekBar() {
        SeekBar sb = new SeekBar(this);
        sb.setMax(100);
        sb.setProgress(mRumbleStrength);
        sb.setSplitTrack(false);
        sb.setProgressTintList(ColorStateList.valueOf(Theme.SIGNAL_COBALT));
        sb.setThumbTintList(ColorStateList.valueOf(Theme.SIGNAL_COBALT));
        sb.setProgressBackgroundTintList(ColorStateList.valueOf(Theme.RULE_STRONG));
        sb.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                if (mUpdatingRumbleSeek || !fromUser) return;
                applyRumbleStrength(progress, true);
            }
            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                applyRumbleStrength(seekBar.getProgress(), true);
            }
        });
        return sb;
    }

    private void applyRumbleStrength(int pct, boolean fromUser) {
        int clamped = Math.max(0, Math.min(100, pct));
        mRumbleStrength = clamped;
        if (fromUser && clamped > 0 && !mRumbleEnable) {
            mRumbleEnable = true;
            mPad.setRumbleEnabled(true);
            if (mChipRumble != null) mChipRumble.setChecked(true);
        }
        mPad.setRumbleStrength(clamped);
        savePrefs();
        pushDaemonCfg();
        syncRumbleSliderUi();
        refreshQuickPanelState();
    }

    private void syncRumbleSliderUi() {
        mUpdatingRumbleSeek = true;
        String pctText = mRumbleStrength + "%";
        float alpha = mRumbleEnable ? 1.0f : 0.55f;
        if (mLauncherRumbleSeek != null) mLauncherRumbleSeek.setProgress(mRumbleStrength);
        if (mLauncherRumblePct != null) mLauncherRumblePct.setText(pctText);
        if (mLauncherRumbleRow != null) mLauncherRumbleRow.setAlpha(alpha);
        if (mQpRumbleSeek != null) mQpRumbleSeek.setProgress(mRumbleStrength);
        if (mQpRumblePct != null) mQpRumblePct.setText(pctText);
        if (mQpRumbleRow != null) mQpRumbleRow.setAlpha(alpha);
        mUpdatingRumbleSeek = false;
    }

    private View makeToggleChip(String label, boolean initial, BoolConsumer onChange) {
        return makeToggleChipObj(label, initial, onChange).view;
    }

    private ToggleChip makeToggleChipObj(String label, boolean initial, BoolConsumer onChange) {
        final boolean[] state = new boolean[]{initial};
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(Theme.dp(this, 8), 0, Theme.dp(this, 6), 0);
        row.setFocusable(true);
        row.setClickable(true);
        row.setMinimumHeight(Theme.dp(this, 44));

        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        tv.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        tv.setSingleLine(true);
        tv.setEllipsize(TextUtils.TruncateAt.END);
        row.addView(tv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView badge = new TextView(this);
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f);
        badge.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        Theme.styleMono(badge);
        badge.setPadding(Theme.dp(this, 5), Theme.dp(this, 2), Theme.dp(this, 5), Theme.dp(this, 2));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.leftMargin = Theme.dp(this, 4);
        row.addView(badge, blp);

        Runnable apply = () -> {
            if (state[0]) {
                row.setBackground(Theme.box(Theme.EMERALD_TINT, Theme.SIGNAL_EMERALD,
                        Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
                tv.setTextColor(Theme.CHALK_INK);
                badge.setText("ON");
                badge.setTextColor(Theme.MIDNIGHT_GROUND);
                badge.setBackground(Theme.box(Theme.SIGNAL_EMERALD, 0, 0, Theme.dp(this, 3)));
            } else {
                row.setBackground(Theme.box(Theme.SLATE_CONTROL, Theme.RULE_STRONG,
                        Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
                tv.setTextColor(Theme.COOL_MUTED);
                badge.setText("OFF");
                badge.setTextColor(Theme.COOL_MUTED);
                badge.setBackground(Theme.box(Theme.MIDNIGHT_GROUND, Theme.RULE_HAIRLINE,
                        Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 3)));
            }
        };
        apply.run();

        row.setOnClickListener(v -> {
            state[0] = !state[0];
            apply.run();
            onChange.accept(state[0]);
        });
        return new ToggleChip(row, state, apply);
    }

    private void refreshSegs() {
        mCodecBtns[0].setBackground(Theme.segmentBg(this, mCodec == 1));
        mCodecBtns[0].setTextColor(mCodec == 1 ? Theme.CHALK_INK : Theme.COOL_MUTED);
        mCodecBtns[1].setBackground(Theme.segmentBg(this, mCodec == 0));
        mCodecBtns[1].setTextColor(mCodec == 0 ? Theme.CHALK_INK : Theme.COOL_MUTED);

        mResBtns[0].setBackground(Theme.segmentBg(this, mResMode == 4));
        mResBtns[0].setTextColor(mResMode == 4 ? Theme.CHALK_INK : Theme.COOL_MUTED);
        mResBtns[1].setBackground(Theme.segmentBg(this, mResMode == 5));
        mResBtns[1].setTextColor(mResMode == 5 ? Theme.CHALK_INK : Theme.COOL_MUTED);

        for (int i = 0; i < mBitrates.length; ++i) {
            boolean sel = (mBitrateMbps == mBitrates[i]);
            mBitrateBtns[i].setBackground(Theme.segmentBg(this, sel));
            mBitrateBtns[i].setTextColor(sel ? Theme.CHALK_INK : Theme.COOL_MUTED);
        }
        refreshQuickPanelState();
    }

    private void rebuildProfileChips() {
        if (mProfileRow == null) return;
        mProfileRow.removeAllViews();

        TextView autoBtn = makeSegButton("Auto", () -> {
            mSelectedUserId = 0;
            savePrefs();
            rebuildProfileChips();
        });
        autoBtn.setPadding(Theme.dp(this, 14), 0, Theme.dp(this, 14), 0);
        autoBtn.setBackground(Theme.box(
                mSelectedUserId == 0 ? Theme.COBALT_TINT : Theme.SLATE_CONTROL,
                mSelectedUserId == 0 ? Theme.SIGNAL_COBALT : Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        autoBtn.setTextColor(mSelectedUserId == 0 ? Theme.CHALK_INK : Theme.COOL_MUTED);
        LinearLayout.LayoutParams alp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, Theme.dp(this, 44));
        alp.rightMargin = Theme.dp(this, 8);
        mProfileRow.addView(autoBtn, alp);

        for (ProfileItem pi : mProfiles) {
            boolean sel = (mSelectedUserId == pi.id);
            String label = (pi.name != null && !pi.name.isEmpty())
                    ? pi.name : String.format("0x%X", pi.id);
            TextView b = makeSegButton(label, () -> {
                mSelectedUserId = pi.id;
                savePrefs();
                rebuildProfileChips();
            });
            b.setPadding(Theme.dp(this, 14), 0, Theme.dp(this, 14), 0);
            b.setBackground(Theme.box(
                    sel ? Theme.COBALT_TINT : Theme.SLATE_CONTROL,
                    sel ? Theme.SIGNAL_COBALT : Theme.RULE_STRONG,
                    Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
            b.setTextColor(sel ? Theme.CHALK_INK : Theme.COOL_MUTED);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, Theme.dp(this, 44));
            lp.rightMargin = Theme.dp(this, 8);
            mProfileRow.addView(b, lp);
        }
    }

    // ---- Stream layer & Quick Panel ----

    private void buildStreamLayer() {
        mStreamLayer = new FrameLayout(this);
        mStreamLayer.setBackgroundColor(Color.BLACK);

        mSurfaceView = new SurfaceView(this);
        mSurfaceView.getHolder().addCallback(this);
        mStreamLayer.addView(mSurfaceView, computeSurface16x9LayoutParams());
        mStreamLayer.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if ((r - l) != (or - ol) || (b - t) != (ob - ot)) {
                layoutSurfaceView16x9();
            }
        });

        // Subtle touch interceptor: 3-finger tap opens Quick Panel; single tap toggles HUD
        mStreamLayer.setOnTouchListener((v, ev) -> {
            if (mQuickPanelOpen) return false;
            if (ev.getActionMasked() == MotionEvent.ACTION_POINTER_DOWN && ev.getPointerCount() >= 3) {
                setQuickPanelOpen(true);
                return true;
            }
            if (ev.getActionMasked() == MotionEvent.ACTION_UP && ev.getPointerCount() == 1) {
                long now = System.currentTimeMillis();
                if (now - mLastBackPressMs < 350) {
                    DirectBridge.nativeRequestKeyframe();
                } else {
                    mHudVisible = !mHudVisible;
                    mHudView.setVisibility(mHudVisible ? View.VISIBLE : View.GONE);
                }
                mLastBackPressMs = now;
            }
            return true;
        });

        mHudView = new TextView(this);
        mHudView.setTextColor(0xEEFFFFFF);
        mHudView.setBackground(Theme.box(0xA60D121D, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 4)));
        Theme.styleMono(mHudView);
        mHudView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        mHudView.setPadding(Theme.dp(this, 12), Theme.dp(this, 7), Theme.dp(this, 12), Theme.dp(this, 7));
        mHudView.setText("PS5 Direct: connecting stream...");
        FrameLayout.LayoutParams hlp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hlp.setMargins(Theme.dp(this, 18), Theme.dp(this, 18), Theme.dp(this, 18), Theme.dp(this, 18));
        mStreamLayer.addView(mHudView, hlp);

        // Quick Panel Scrim + Right Drawer
        mQuickScrim = new FrameLayout(this);
        mQuickScrim.setBackgroundColor(0x66000000);
        mQuickScrim.setVisibility(View.GONE);
        mQuickScrim.setOnClickListener(v -> setQuickPanelOpen(false));

        mQuickPanel = new LinearLayout(this);
        mQuickPanel.setOrientation(LinearLayout.VERTICAL);
        mQuickPanel.setBackground(Theme.box(Theme.QUICK_SCRIM, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 6)));
        mQuickPanel.setPadding(Theme.dp(this, 18), Theme.dp(this, 18), Theme.dp(this, 18), Theme.dp(this, 18));
        mQuickPanel.setClickable(true);

        mQuickPanel.addView(makeHeading("Quick Panel"));
        mQpStatsLine = new TextView(this);
        mQpStatsLine.setTextColor(Theme.COOL_MUTED);
        mQpStatsLine.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        Theme.styleMono(mQpStatsLine);
        mQpStatsLine.setText("--");
        LinearLayout.LayoutParams qslp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        qslp.topMargin = Theme.dp(this, 4);
        qslp.bottomMargin = Theme.dp(this, 12);
        mQuickPanel.addView(mQpStatsLine, qslp);

        TextView psBtn = makeSecondaryButton("PS Button");
        psBtn.setOnClickListener(v -> {
            setQuickPanelOpen(false);
            mHandler.postDelayed(() -> mPad.pulseButton(DualSenseController.PS_PS, 140), 60);
        });
        mQuickPanel.addView(psBtn, qpBtnLp());

        TextView tpBtn = makeSecondaryButton("Touchpad Click");
        tpBtn.setOnClickListener(v -> {
            setQuickPanelOpen(false);
            mHandler.postDelayed(() -> mPad.pulseButton(DualSenseController.PS_TOUCHPAD, 90), 60);
        });
        mQuickPanel.addView(tpBtn, qpBtnLp());

        TextView kfBtn = makeSecondaryButton("Force Keyframe");
        kfBtn.setOnClickListener(v -> {
            DirectBridge.nativeRequestKeyframe();
            setQuickPanelOpen(false);
        });
        mQuickPanel.addView(kfBtn, qpBtnLp());

        mQuickPanel.addView(makeFieldLabel("Quick Toggles"));
        LinearLayout tRow1 = new LinearLayout(this);
        tRow1.setOrientation(LinearLayout.HORIZONTAL);
        mQpHudBtn = makeSecondaryButton("HUD");
        mQpHudBtn.setOnClickListener(v -> {
            mHudVisible = !mHudVisible;
            mHudView.setVisibility(mHudVisible ? View.VISIBLE : View.GONE);
            refreshQuickPanelState();
        });
        mQpRumbleBtn = makeSecondaryButton("Rumble");
        mQpRumbleBtn.setOnClickListener(v -> {
            mRumbleEnable = !mRumbleEnable;
            mPad.setRumbleEnabled(mRumbleEnable);
            if (mChipRumble != null) mChipRumble.setChecked(mRumbleEnable);
            savePrefs();
            pushDaemonCfg();
            syncRumbleSliderUi();
            refreshQuickPanelState();
        });
        LinearLayout.LayoutParams trLp1 = new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f);
        trLp1.rightMargin = Theme.dp(this, 6);
        tRow1.addView(mQpHudBtn, trLp1);
        tRow1.addView(mQpRumbleBtn, new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f));
        mQuickPanel.addView(tRow1);

        LinearLayout tRow2 = new LinearLayout(this);
        tRow2.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams tRow2Lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tRow2Lp.topMargin = Theme.dp(this, 6);
        mQpTrigBtn = makeSecondaryButton("Triggers");
        mQpTrigBtn.setOnClickListener(v -> {
            mTriggersEnable = !mTriggersEnable;
            if (mChipTriggers != null) mChipTriggers.setChecked(mTriggersEnable);
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        mQpLightBtn = makeSecondaryButton("Lightbar");
        mQpLightBtn.setOnClickListener(v -> {
            mLightbarEnable = !mLightbarEnable;
            mPad.setLightbarEnabled(mLightbarEnable);
            if (mChipLightbar != null) mChipLightbar.setChecked(mLightbarEnable);
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        LinearLayout.LayoutParams trLp2 = new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f);
        trLp2.rightMargin = Theme.dp(this, 6);
        tRow2.addView(mQpTrigBtn, trLp2);
        tRow2.addView(mQpLightBtn, new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f));
        mQuickPanel.addView(tRow2, tRow2Lp);

        LinearLayout tRow3 = new LinearLayout(this);
        tRow3.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams tRow3Lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tRow3Lp.topMargin = Theme.dp(this, 6);
        mQpGyroBtn = makeSecondaryButton("Gyro");
        mQpGyroBtn.setOnClickListener(v -> {
            mGyroEnable = !mGyroEnable;
            mPad.setGyroEnabled(mGyroEnable);
            if (mChipGyro != null) mChipGyro.setChecked(mGyroEnable);
            savePrefs();
            pushDaemonCfg();
            refreshQuickPanelState();
        });
        mQpSmoothBtn = makeSecondaryButton("Smooth Pace");
        mQpSmoothBtn.setOnClickListener(v -> {
            mSmoothPacing = !mSmoothPacing;
            DirectBridge.nativeSetSmoothPacing(mSmoothPacing);
            if (mChipSmooth != null) mChipSmooth.setChecked(mSmoothPacing);
            savePrefs();
            refreshQuickPanelState();
        });
        LinearLayout.LayoutParams trLp3 = new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f);
        trLp3.rightMargin = Theme.dp(this, 6);
        tRow3.addView(mQpGyroBtn, trLp3);
        tRow3.addView(mQpSmoothBtn, new LinearLayout.LayoutParams(0, Theme.dp(this, 42), 1f));
        mQuickPanel.addView(tRow3, tRow3Lp);

        mQpFbBtn = makeSecondaryButton("Front-Buffer");
        mQpFbBtn.setOnClickListener(v -> {
            mFrontBuffer = !mFrontBuffer;
            DirectBridge.nativeSetFrontBuffer(mFrontBuffer);
            if (mChipFb != null) mChipFb.setChecked(mFrontBuffer);
            savePrefs();
            refreshQuickPanelState();
            if (mInStream) {
                recreateSurfaceView();
            }
        });
        LinearLayout.LayoutParams trLp4 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 42));
        trLp4.topMargin = Theme.dp(this, 6);
        mQuickPanel.addView(mQpFbBtn, trLp4);

        mQuickPanel.addView(makeFieldLabel("Rumble Strength"));
        mQpRumbleRow = new LinearLayout(this);
        mQpRumbleRow.setOrientation(LinearLayout.HORIZONTAL);
        mQpRumbleRow.setGravity(Gravity.CENTER_VERTICAL);
        mQpRumbleRow.setBackground(Theme.box(Theme.SLATE_CONTROL, Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        mQpRumbleRow.setPadding(Theme.dp(this, 10), 0, Theme.dp(this, 10), 0);
        mQpRumbleSeek = makeRumbleSeekBar();
        LinearLayout.LayoutParams qskLp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        qskLp.rightMargin = Theme.dp(this, 8);
        mQpRumbleRow.addView(mQpRumbleSeek, qskLp);
        mQpRumblePct = new TextView(this);
        mQpRumblePct.setText(mRumbleStrength + "%");
        mQpRumblePct.setTextColor(Theme.CHALK_INK);
        mQpRumblePct.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        mQpRumblePct.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        mQpRumblePct.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        Theme.styleMono(mQpRumblePct);
        mQpRumbleRow.addView(mQpRumblePct, new LinearLayout.LayoutParams(
                Theme.dp(this, 42), ViewGroup.LayoutParams.WRAP_CONTENT));
        mQuickPanel.addView(mQpRumbleRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 42)));

        mQuickPanel.addView(makeFieldLabel("Bitrate (Mbps)"));
        LinearLayout qBrSeg = makeSegContainer();
        for (int i = 0; i < mQpBrVals.length; ++i) {
            final int val = mQpBrVals[i];
            mQpBrBtns[i] = makeSegButton(String.valueOf(val), () -> {
                mBitrateMbps = val;
                savePrefs();
                refreshSegs();
                DirectBridge.nativeStartStream(mCodec, mResMode, mBitrateMbps,
                        mAudioEnable, true, true, mHdrEnable, mSelectedUserId);
            });
            Theme.styleMono(mQpBrBtns[i]);
            qBrSeg.addView(mQpBrBtns[i], new LinearLayout.LayoutParams(0, Theme.dp(this, 44), 1f));
        }
        mQuickPanel.addView(qBrSeg);

        View qSpacer = new View(this);
        mQuickPanel.addView(qSpacer, new LinearLayout.LayoutParams(1, 0, 1f));

        TextView resumeBtn = new TextView(this);
        resumeBtn.setText("Resume Display");
        resumeBtn.setGravity(Gravity.CENTER);
        resumeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f);
        resumeBtn.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        resumeBtn.setTextColor(Theme.MIDNIGHT_GROUND);
        resumeBtn.setBackground(Theme.primaryButtonBg(this));
        resumeBtn.setOnClickListener(v -> setQuickPanelOpen(false));
        LinearLayout.LayoutParams resLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 48));
        resLp.bottomMargin = Theme.dp(this, 8);
        mQuickPanel.addView(resumeBtn, resLp);

        TextView menuBtn = new TextView(this);
        menuBtn.setText("Return to Launcher");
        menuBtn.setGravity(Gravity.CENTER);
        menuBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f);
        menuBtn.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
        menuBtn.setTextColor(Theme.CORAL_INK);
        menuBtn.setBackground(Theme.dangerOutlineBg(this));
        menuBtn.setOnClickListener(v -> exitStreamMode());
        mQuickPanel.addView(menuBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 48)));

        FrameLayout.LayoutParams qplp = new FrameLayout.LayoutParams(
                Theme.dp(this, 320), ViewGroup.LayoutParams.MATCH_PARENT, Gravity.END);
        qplp.setMargins(Theme.dp(this, 12), Theme.dp(this, 12), Theme.dp(this, 12), Theme.dp(this, 12));
        mQuickScrim.addView(mQuickPanel, qplp);
        mStreamLayer.addView(mQuickScrim, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        refreshQuickPanelState();
    }

    private LinearLayout.LayoutParams qpBtnLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Theme.dp(this, 44));
        lp.bottomMargin = Theme.dp(this, 6);
        return lp;
    }

    private void refreshQuickPanelState() {
        if (mQpHudBtn == null) return;
        styleToggleChip(mQpHudBtn, mHudVisible);
        styleToggleChip(mQpRumbleBtn, mRumbleEnable);
        if (mQpTrigBtn != null) styleToggleChip(mQpTrigBtn, mTriggersEnable);
        styleToggleChip(mQpLightBtn, mLightbarEnable);
        styleToggleChip(mQpGyroBtn, mGyroEnable);
        if (mQpSmoothBtn != null) styleToggleChip(mQpSmoothBtn, mSmoothPacing);
        if (mQpFbBtn != null) styleToggleChip(mQpFbBtn, mFrontBuffer);
        for (int i = 0; i < mQpBrVals.length; ++i) {
            boolean sel = (mBitrateMbps == mQpBrVals[i]);
            mQpBrBtns[i].setBackground(Theme.segmentBg(this, sel));
            mQpBrBtns[i].setTextColor(sel ? Theme.CHALK_INK : Theme.COOL_MUTED);
        }
        syncRumbleSliderUi();
    }

    private void styleToggleChip(TextView tv, boolean on) {
        tv.setBackground(Theme.box(
                on ? Theme.EMERALD_TINT : Theme.SLATE_CONTROL,
                on ? Theme.SIGNAL_EMERALD : Theme.RULE_STRONG,
                Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
        tv.setTextColor(on ? Theme.EMERALD_INK : Theme.COOL_MUTED);
    }

    private void setQuickPanelOpen(boolean open) {
        mQuickPanelOpen = open;
        mQuickScrim.setVisibility(open ? View.VISIBLE : View.GONE);
        if (mInStream) {
            if (open) {
                DirectBridge.nativeSetDaemonCfg(false, mRumbleEnable, mLightbarEnable,
                        mTriggersEnable, mGyroEnable, false, mRumbleStrength);
                mPad.setForwardEnabled(false);
            } else {
                applyInputForwarding(true);
            }
        }
    }

    private void applyInputForwarding(boolean active) {
        if (active && mHidrawAvailable) {
            mPad.setForwardEnabled(false);
            DirectBridge.nativeSetDaemonCfg(true, mRumbleEnable, mLightbarEnable,
                    mTriggersEnable, mGyroEnable, true, mRumbleStrength);
        } else if (active) {
            DirectBridge.nativeSetDaemonCfg(false, mRumbleEnable, mLightbarEnable,
                    mTriggersEnable, mGyroEnable, false, mRumbleStrength);
            mPad.setForwardEnabled(true);
        } else {
            DirectBridge.nativeSetDaemonCfg(false, mRumbleEnable, mLightbarEnable,
                    mTriggersEnable, mGyroEnable, false, mRumbleStrength);
            mPad.setForwardEnabled(false);
        }
    }

    private void pushDaemonCfg() {
        if (!mDaemonConnected) return;
        boolean active = (mInStream && !mQuickPanelOpen) || mPadOnlyActive;
        boolean fwd = active && mHidrawAvailable;
        DirectBridge.nativeSetDaemonCfg(fwd, mRumbleEnable, mLightbarEnable,
                mTriggersEnable, mGyroEnable, fwd, mRumbleStrength);
    }

    private void togglePadOnlyAdapter() {
        if (!mDaemonConnected || !mHostInfoReady) return;
        mPadOnlyActive = !mPadOnlyActive;
        if (mPadOnlyActive) {
            DirectBridge.nativeStartPadOnly(true, mSelectedUserId);
            applyInputForwarding(true);
        } else {
            applyInputForwarding(false);
            DirectBridge.nativeStopStream();
        }
        refreshStartButtonState();
    }

    // ---- Mode switching ----

    private void enterStreamMode() {
        if (mInStream) return;
        mPadOnlyActive = false;
        mAutoCountdownSec = -1;
        mHandler.removeCallbacks(mAutoTick);
        mInStream = true;
        mQuickPanelOpen = false;
        mQuickScrim.setVisibility(View.GONE);
        mHudVisible = mHudOnStart;
        mHudView.setVisibility(mHudVisible ? View.VISIBLE : View.GONE);
        mLauncherScroll.setVisibility(View.GONE);
        mStreamLayer.setVisibility(View.VISIBLE);
        if (Build.VERSION.SDK_INT >= 26) {
            getWindow().setColorMode((mHdrEnable && mCodec == 1)
                    ? ActivityInfo.COLOR_MODE_HDR
                    : ActivityInfo.COLOR_MODE_DEFAULT);
        }
        applySystemBars(true);
        applyInputForwarding(true);

        if (mSurfaceReady) {
            DirectBridge.nativeAttachSurface(mSurfaceView.getHolder().getSurface());
        }
        DirectBridge.nativeSetFrontBuffer(mFrontBuffer);
        DirectBridge.nativeStartStream(mCodec, mResMode, mBitrateMbps,
                mAudioEnable, true, true, mHdrEnable, mSelectedUserId);
    }

    private void exitStreamMode() {
        mAutoConnectCanceled = true; // prevent immediate re-entry
        mAutoCountdownSec = -1;
        mPadOnlyActive = false;
        mHandler.removeCallbacks(mAutoTick);
        mInStream = false;
        mQuickPanelOpen = false;
        mQuickScrim.setVisibility(View.GONE);
        applyInputForwarding(false);
        DirectBridge.nativeStopStream();
        DirectBridge.nativeDetachSurface();
        if (Build.VERSION.SDK_INT >= 26) {
            getWindow().setColorMode(ActivityInfo.COLOR_MODE_DEFAULT);
        }
        mStreamLayer.setVisibility(View.GONE);
        recreateSurfaceView();
        mLauncherScroll.setVisibility(View.VISIBLE);
        applySystemBars(false);
        refreshStartButtonState();
    }

    private FrameLayout.LayoutParams computeSurface16x9LayoutParams() {
        int lw = mStreamLayer != null ? mStreamLayer.getWidth() : 0;
        int lh = mStreamLayer != null ? mStreamLayer.getHeight() : 0;
        if (lw <= 0 || lh <= 0) {
            android.util.DisplayMetrics dm = getResources().getDisplayMetrics();
            lw = Math.max(dm.widthPixels, dm.heightPixels);
            lh = Math.min(dm.widthPixels, dm.heightPixels);
        }
        int tw = lw;
        int th = lh;
        if (lw > 0 && lh > 0) {
            double sa = (double) lw / (double) lh;
            double va = 16.0 / 9.0;
            if (sa > va) {
                th = lh;
                tw = (int) Math.round(lh * va);
                if (tw > lw) tw = lw;
            } else {
                tw = lw;
                th = (int) Math.round(lw / va);
                if (th > lh) th = lh;
            }
            tw &= ~1;
            th &= ~1;
        }
        return new FrameLayout.LayoutParams(tw, th, Gravity.CENTER);
    }

    private void layoutSurfaceView16x9() {
        if (mSurfaceView == null || mStreamLayer == null) return;
        mSurfaceView.setLayoutParams(computeSurface16x9LayoutParams());
    }

    private void recreateSurfaceView() {
        if (mStreamLayer == null) return;
        if (mSurfaceView != null) {
            try { mSurfaceView.getHolder().removeCallback(this); } catch (Throwable ignored) {}
            mStreamLayer.removeView(mSurfaceView);
        }
        mSurfaceReady = false;
        mSurfaceView = new SurfaceView(this);
        mSurfaceView.getHolder().addCallback(this);
        mStreamLayer.addView(mSurfaceView, 0, computeSurface16x9LayoutParams());
    }

    private void commitPs5IpFromField() {
        if (mPs5IpEdit == null) return;
        String val = mPs5IpEdit.getText().toString().trim();
        if (!val.isEmpty() && !val.equals(mPs5Ip)) {
            mPs5Ip = val;
            savePrefs();
        }
    }

    private void hideKeyboard(View v) {
        if (v == null) return;
        InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        if (imm != null) imm.hideSoftInputFromWindow(v.getWindowToken(), 0);
    }

    private void startOneClickSetup() {
        if (mSetupBusy) return;
        commitPs5IpFromField();
        hideKeyboard(mPs5IpEdit);
        if (mLauncherRoot != null) mLauncherRoot.requestFocus();
        mSetupBusy = true;
        mSetupStatusMsg = "Starting one-click setup...";
        refreshStartButtonState();

        OneClickSetup.runFullSetup(this, mPs5Ip, () -> mDaemonConnected,
                () -> mDaemonConnected && mHostInfoReady,
                new OneClickSetup.Callback() {
                    @Override
                    public void onProgress(String message) {
                        mSetupStatusMsg = message;
                        if (mStartHint != null) {
                            mStartHint.setText(message);
                            mStartHint.setTextColor(Theme.COOL_MUTED);
                        }
                        DirectBridge.nativeQueryHostInfo();
                    }

                    @Override
                    public void onPs5IpFound(String ip) {
                        mPs5Ip = ip;
                        if (mPs5IpEdit != null) mPs5IpEdit.setText(ip);
                        savePrefs();
                    }

                    @Override
                    public void onFinished(boolean readyForStream, String summary) {
                        mSetupBusy = false;
                        mSetupStatusMsg = readyForStream ? null : summary;
                        DirectBridge.nativeQueryHostInfo();
                        pollTelemetry();
                        refreshStartButtonState();
                        if (readyForStream && !mInStream) {
                            enterStreamMode();
                        }
                    }
                });
    }

    private void startSendElfOnly() {
        if (mSetupBusy) return;
        commitPs5IpFromField();
        hideKeyboard(mPs5IpEdit);
        if (mLauncherRoot != null) mLauncherRoot.requestFocus();
        mSetupBusy = true;
        mSetupStatusMsg = "Sending ELF to PS5...";
        refreshStartButtonState();

        OneClickSetup.sendElfOnly(this, mPs5Ip, () -> mDaemonConnected,
                () -> mDaemonConnected && mHostInfoReady,
                new OneClickSetup.Callback() {
                    @Override
                    public void onProgress(String message) {
                        mSetupStatusMsg = message;
                        if (mStartHint != null) {
                            mStartHint.setText(message);
                            mStartHint.setTextColor(Theme.COOL_MUTED);
                        }
                    }

                    @Override
                    public void onPs5IpFound(String ip) {
                        mPs5Ip = ip;
                        if (mPs5IpEdit != null) mPs5IpEdit.setText(ip);
                        savePrefs();
                    }

                    @Override
                    public void onFinished(boolean readyForStream, String summary) {
                        mSetupBusy = false;
                        mSetupStatusMsg = summary;
                        DirectBridge.nativeQueryHostInfo();
                        pollTelemetry();
                        refreshStartButtonState();
                    }
                });
    }

    private void refreshStartButtonState() {
        if (mStartBtn == null) return;
        boolean ready = mDaemonConnected && mHostInfoReady;
        Theme.setEnabledAlpha(mStartBtn, !mSetupBusy);
        if (mSendElfBtn != null) Theme.setEnabledAlpha(mSendElfBtn, !mSetupBusy);
        if (mPadAdapterBtn != null) {
            Theme.setEnabledAlpha(mPadAdapterBtn, ready && mHidrawAvailable);
            if (mPadOnlyActive) {
                mPadAdapterBtn.setText("Adapter Active");
                mPadAdapterBtn.setBackground(Theme.box(Theme.EMERALD_TINT, Theme.SIGNAL_EMERALD,
                        Math.max(1, Theme.dp(this, 1)), Theme.dp(this, 5)));
                mPadAdapterBtn.setTextColor(Theme.EMERALD_INK);
            } else {
                mPadAdapterBtn.setText("Pad Adapter");
                mPadAdapterBtn.setBackground(Theme.secondaryButtonBg(this));
                mPadAdapterBtn.setTextColor(Theme.CHALK_INK);
            }
        }
        if (mSetupBusy) {
            mStartBtn.setText("Setting up...");
            if (mSetupStatusMsg != null) {
                mStartHint.setText(mSetupStatusMsg);
                mStartHint.setTextColor(Theme.COOL_MUTED);
            }
            return;
        }
        if (ready) {
            mSetupStatusMsg = null;
            mStartHint.setTextColor(Theme.COOL_MUTED);
            if (mPadOnlyActive) {
                mStartBtn.setText("Start Display");
                mStartHint.setText("Pad Adapter active (<0.3 ms HID -> USB-C). Screen can sleep while playing on TV.");
            } else if (mAutoCountdownSec <= 0) {
                mStartBtn.setText("Start Display");
                mStartHint.setText("Back gesture or 3-finger tap opens Quick Panel while streaming.");
            }
        } else {
            mStartBtn.setText("One-Click Setup & Start");
            if (mSetupStatusMsg != null && !mSetupStatusMsg.isEmpty()) {
                mStartHint.setText(mSetupStatusMsg);
                mStartHint.setTextColor(Theme.AMBER_INK);
            } else if (!mDaemonConnected) {
                mStartHint.setText("Tap to start USB daemon, unlock 120 Hz, send PS5 ELF, and launch.");
                mStartHint.setTextColor(Theme.COOL_MUTED);
            } else {
                mStartHint.setText("USB daemon online — tap to send ps5_direct_disp.elf and launch.");
                mStartHint.setTextColor(Theme.COOL_MUTED);
            }
        }
    }

    // ---- Telemetry & auto-detect ----

    private void pollTelemetry() {
        mPad.scanDevices();
        updateControllerUi();

        String raw = DirectBridge.nativeGetTelemetryJson();
        if (raw == null) return;
        try {
            JSONObject obj = new JSONObject(raw);
            boolean conn = obj.optBoolean("connected", false);
            double rtt = obj.optDouble("usb_rtt_ms", 0.0);
            boolean streaming = obj.optBoolean("streaming", false);
            String codec = obj.optString("codec", "HEVC");
            String cimpl = obj.optString("codec_impl", "");
            int w = obj.optInt("width", 0);
            int h = obj.optInt("height", 0);
            double fps = obj.optDouble("fps", 0.0);
            double mbps = obj.optDouble("mbps", 0.0);
            double decAvg = obj.optDouble("dec_avg_ms", 0.0);
            double decP95 = obj.optDouble("dec_p95_ms", 0.0);
            double paceP95 = obj.optDouble("pace_p95_ms", 0.0);
            long drops = obj.optLong("drops", 0);
            long padTx = obj.optLong("pad_tx", 0);
            JSONObject hi = obj.optJSONObject("host_info");
            JSONObject ds = obj.optJSONObject("daemon_status");
            if (ds != null) {
                boolean hadHid = mHidrawAvailable;
                mHidrawAvailable = (ds.optInt("hidraw", 0) == 1);
                mHidrawGrabbed = (ds.optInt("grabbed", 0) == 1);
                mHidTxReports = ds.optLong("hid_tx", 0);
                mHidBatt = ds.optInt("batt", -1);
                mPadOnlyActive = (ds.optInt("pad_only", 0) == 1);
                mUsbEnabled = (ds.optInt("usb_en", 0) == 1);
                if (!hadHid && mHidrawAvailable && mInStream && !mQuickPanelOpen) {
                    applyInputForwarding(true);
                }
            }

            mDaemonConnected = conn;
            mHostInfoReady = conn && (hi != null);
            if (!conn) {
                mHidrawAvailable = false;
                mHidrawGrabbed = false;
                mPadOnlyActive = false;
                mUsbEnabled = false;
                mHidBatt = -1;
            }

            // Stage 2: USB-C Link
            if (conn && (mUsbEnabled || hi != null)) {
                setStage(mStage2Dot, mStage2Status, mStage2Meta,
                        Theme.SIGNAL_EMERALD, "Connected (127.0.0.1:47950)",
                        rtt > 0.0 ? String.format("RTT %.2f ms · FunctionFS AIO", rtt)
                                : "Probing USB RTT...");
            } else if (conn) {
                setStage(mStage2Dot, mStage2Status, mStage2Meta,
                        Theme.NIGHT_AMBER, "Daemon online — USB unplugged",
                        "Plug USB-C into PS5 front port");
            } else {
                setStage(mStage2Dot, mStage2Status, mStage2Meta,
                        Theme.FAULT_CORAL, "Daemon offline", "127.0.0.1:47950 unreachable");
            }

            // Stage 1: PS5 Console
            if (conn && hi != null) {
                String fw = hi.optString("fw", "?");
                String uname = hi.optString("user_name", "");
                int hStream = hi.optInt("streaming", 0);
                int padOpen = hi.optInt("pad_open", 0);
                String stText = hStream == 1
                        ? "Streaming" + (padOpen == 1 ? " · Pad Bound" : "")
                        : "Standby — Avcap2 Ready";
                setStage(mStage1Dot, mStage1Status, mStage1Meta,
                        Theme.SIGNAL_EMERALD, stText,
                        "FW " + fw + (uname.isEmpty() ? "" : " · " + uname));

                JSONArray arr = hi.optJSONArray("profiles");
                if (arr != null) {
                    String sig = arr.toString();
                    if (!sig.equals(mLastProfilesSig)) {
                        mLastProfilesSig = sig;
                        mProfiles.clear();
                        for (int i = 0; i < arr.length(); ++i) {
                            JSONObject p = arr.optJSONObject(i);
                            if (p != null) {
                                mProfiles.add(new ProfileItem(
                                        p.optInt("id", 0), p.optString("name", "")));
                            }
                        }
                        rebuildProfileChips();
                    }
                }
            } else if (conn) {
                setStage(mStage1Dot, mStage1Status, mStage1Meta,
                        Theme.NIGHT_AMBER, "Waiting for PS5 sender", "Run ps5_direct_disp.elf");
            } else {
                setStage(mStage1Dot, mStage1Status, mStage1Meta,
                        Theme.FAULT_CORAL, "Unreachable", "Connect USB-C cable");
            }

            // Top link pill
            if (conn && hi != null) {
                mTopLinkPill.setText(streaming ? "Streaming Live"
                        : (mPadOnlyActive ? "Pad Adapter Active" : "USB Ready"));
                Theme.stylePill(this, mTopLinkPill, Theme.EMERALD_TINT, Theme.SIGNAL_EMERALD, Theme.EMERALD_INK);
            } else if (conn) {
                mTopLinkPill.setText("Waiting for PS5");
                Theme.stylePill(this, mTopLinkPill, Theme.AMBER_TINT, Theme.NIGHT_AMBER, Theme.AMBER_INK);
            } else {
                mTopLinkPill.setText("Daemon Offline");
                Theme.stylePill(this, mTopLinkPill, Theme.CORAL_TINT, Theme.FAULT_CORAL, Theme.CORAL_INK);
            }

            // HUD + Quick Panel telemetry
            if (mInStream) {
                int batt = mHidBatt >= 0 ? mHidBatt : mPad.getBatteryPct();
                String padStr = mHidrawAvailable
                        ? ("HID" + (mHidrawGrabbed ? "*" : "") + " " + (batt >= 0 ? batt + "%" : "ON"))
                        : (mPad.isConnected() ? (batt >= 0 ? "Pad " + batt + "%" : "Pad ON") : "No Pad");
                long shownTx = mHidrawAvailable ? mHidTxReports : padTx;
                boolean isHdr = obj.optBoolean("hdr", false);
                boolean isFb = obj.optBoolean("front_buffer", false);
                double blitMs = obj.optDouble("blit_avg_ms", 0.0);
                String cName = (isHdr && "HEVC".equals(codec)) ? "HEVC10" : codec;
                String tag = cimpl.contains("low_latency") ? (cName + " LL") : cName;
                if (isFb) tag += " HWC";
                String line = isFb
                        ? String.format(
                                "%s %dx%d | %.1f fps | %.1f Mbps | dec %.2f/%.2f ms | hwc %.2f ms | usb %.2f ms | %s | tx=%d | drops=%d",
                                tag, w, h, fps, mbps, decAvg, decP95, blitMs, rtt, padStr, shownTx, drops)
                        : String.format(
                                "%s %dx%d | %.1f fps | %.1f Mbps | dec %.2f/%.2f ms | pace %.1f ms | usb %.2f ms | %s | tx=%d | drops=%d",
                                tag, w, h, fps, mbps, decAvg, decP95, paceP95, rtt, padStr, shownTx, drops);
                mHudView.setText(line);
                mQpStatsLine.setText(String.format("%s %dx%d · %.1f fps · dec %.2f ms",
                        tag, w, h, fps, decAvg));
            }

            refreshStartButtonState();
            if (mAutoConnect && !mAutoConnectCanceled && !mInStream &&
                    mDaemonConnected && mHostInfoReady && mAutoCountdownSec < 0) {
                mAutoCountdownSec = 2;
                mHandler.removeCallbacks(mAutoTick);
                mHandler.post(mAutoTick);
            }
        } catch (Throwable ignored) {}
    }

    private void setStage(TextView dot, TextView status, TextView meta,
                          int color, String stText, String metaText) {
        int dsz = Theme.dp(this, 10);
        dot.setBackground(Theme.box(color, 0, 0, dsz / 2f));
        status.setText(stText);
        if (color == Theme.SIGNAL_EMERALD) status.setTextColor(Theme.EMERALD_INK);
        else if (color == Theme.NIGHT_AMBER) status.setTextColor(Theme.AMBER_INK);
        else status.setTextColor(Theme.CORAL_INK);
        meta.setText(metaText);
    }

    private void updateControllerUi() {
        if (mPad == null || mPadViz == null || mStage3Dot == null) return;
        boolean hasPad = mPad.isConnected();
        mPadViz.setConnected(hasPad);
        Theme.setEnabledAlpha(mTestRumbleBtn, (hasPad && mPad.hasVibrator()) || mHidrawAvailable);

        if (hasPad) {
            int batt = mHidBatt >= 0 ? mHidBatt : mPad.getBatteryPct();
            String battStr = batt >= 0 ? (batt + "%") : "--";
            StringBuilder caps = new StringBuilder();
            if (mHidrawAvailable) caps.append("Direct HID (<0.3 ms)");
            if (mPad.hasVibrator()) {
                if (caps.length() > 0) caps.append(" · ");
                caps.append("Rumble");
            }
            if (mHidrawAvailable) caps.append(" · Trig");
            if (mPad.hasLights()) {
                if (caps.length() > 0) caps.append(" · ");
                caps.append("Light");
            }
            if (mPad.hasTouchpad()) {
                if (caps.length() > 0) caps.append(" · ");
                caps.append("Touch");
            }
            setStage(mStage3Dot, mStage3Status, mStage3Meta,
                    Theme.SIGNAL_EMERALD, mPad.getName() + " · " + battStr,
                    mHidrawAvailable ? caps.toString()
                            : (mPad.getVidPid() + " · " + (caps.length() > 0 ? caps.toString() : "Gamepad")));
            mPadVizMeta.setText((mHidrawAvailable ? "Direct HID · " : "") +
                    mPad.getVidPid() + " · Batt " + battStr);
        } else {
            setStage(mStage3Dot, mStage3Status, mStage3Meta,
                    Theme.NIGHT_AMBER, "No controller paired", "Pair DualSense via Bluetooth or USB");
            mPadVizMeta.setText("No controller");
        }
    }

    // ---- DualSenseController.Listener ----

    @Override
    public void onControllerChanged() {
        runOnUiThread(this::updateControllerUi);
    }

    @Override
    public void onStateUpdated(int buttons, int lx, int ly, int rx, int ry, int l2, int r2,
                               int touchCount, int t0x, int t0y) {
        if (!mInStream && mPadViz != null) {
            mPadViz.update(buttons, lx, ly, rx, ry, l2, r2, touchCount, t0x, t0y);
        }
    }

    // ---- Hardware input dispatch ----

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (!mQuickPanelOpen && mPad != null && mPad.handleKeyEvent(event)) {
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (!mQuickPanelOpen && mPad != null && mPad.handleMotionEvent(event)) {
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent ev) {
        // Prevent DualSense touchpad from ever triggering Android mouse pointer/click while streaming.
        if (mInStream && !mQuickPanelOpen && ev != null) {
            int src = ev.getSource();
            boolean isTouchscreen = (src & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN;
            boolean isPadPtr = (src & InputDevice.SOURCE_TOUCHPAD) == InputDevice.SOURCE_TOUCHPAD
                    || (src & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE;
            if (!isTouchscreen && isPadPtr) {
                if (!mHidrawAvailable && mPad != null) mPad.handleMotionEvent(ev);
                return true;
            }
        }
        return super.dispatchTouchEvent(ev);
    }

    // ---- SurfaceHolder.Callback ----

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        Surface surface = holder.getSurface();
        if (surface == null || !surface.isValid()) return;
        mSurfaceReady = true;
        if (Build.VERSION.SDK_INT >= 31) {
            surface.setFrameRate(120.0f, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS);
        }
        if (mInStream) {
            DirectBridge.nativeAttachSurface(surface);
        }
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
        mSurfaceReady = false;
        DirectBridge.nativeDetachSurface();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus && mInStream) applySystemBars(true);
    }

    @Override
    protected void onDestroy() {
        mHandler.removeCallbacks(mPollTick);
        mHandler.removeCallbacks(mAutoTick);
        if (Build.VERSION.SDK_INT >= 33 && mBackCallback != null) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(mBackCallback);
        }
        if (mPad != null) mPad.stop();
        DirectBridge.setPadOutputListener(null);
        DirectBridge.nativeShutdown();
        super.onDestroy();
    }
}
