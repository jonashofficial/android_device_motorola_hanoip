package org.motorola.hanoip.stereo;

import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.audiofx.DynamicsProcessing;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemProperties;
import android.util.Log;

public class StereoApplication extends Application {
    private static final String TAG = "HanoipStereo";
    private static final String PROP_MUSIC_VOL = "sys.audio.hanoip.music_vol";
    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String EXTRA_VOLUME_STREAM_TYPE = "android.media.EXTRA_VOLUME_STREAM_TYPE";
    private static final String EXTRA_VOLUME_STREAM_VALUE = "android.media.EXTRA_VOLUME_STREAM_VALUE";

    private static final float[] CUTOFFS = {100f, 220f, 420f, 800f, 1800f, 4000f, 8000f, 16000f};
    private static final float[] LEFT_TWEETER_EQ = {-24.0f, -24.0f, -14.0f, -1.0f, -3.5f, +2.5f, +4.5f, +5.0f};
    private static final float[] RIGHT_WOOFER_EQ = {+7.5f, +5.5f, +2.0f, -1.0f, -0.5f, +1.5f, +2.5f, +2.0f};

    private AudioManager mAudioManager;
    private DynamicsProcessing mDp;
    private boolean mDspEnabled = false;

    @Override
    public void onCreate() {
        super.onCreate();
        mAudioManager = getSystemService(AudioManager.class);
        if (mAudioManager == null) return;

        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_VOLUME_CHANGED);
        filter.addAction(AudioManager.ACTION_HEADSET_PLUG);
        registerReceiver(new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                if (ACTION_VOLUME_CHANGED.equals(intent.getAction())) {
                    int stream = intent.getIntExtra(EXTRA_VOLUME_STREAM_TYPE, -1);
                    if (stream == AudioManager.STREAM_MUSIC) {
                        int vol = intent.getIntExtra(EXTRA_VOLUME_STREAM_VALUE,
                                mAudioManager.getStreamVolume(AudioManager.STREAM_MUSIC));
                        updateSpeakerDsp(vol);
                        return;
                    }
                }
                updateSpeakerDsp();
            }
        }, filter, Context.RECEIVER_EXPORTED);

        mAudioManager.registerAudioDeviceCallback(new AudioDeviceCallback() {
            @Override
            public void onAudioDevicesAdded(AudioDeviceInfo[] addedDevices) {
                updateSpeakerDsp();
            }

            @Override
            public void onAudioDevicesRemoved(AudioDeviceInfo[] removedDevices) {
                updateSpeakerDsp();
            }
        }, new Handler(Looper.getMainLooper()));

        mAudioManager.addOnModeChangedListener(getMainExecutor(), mode -> updateSpeakerDsp());

        updateSpeakerDsp();
        Log.i(TAG, "HanoipStereo initialized");
    }

    private void syncMusicVolume(int vol) {
        try {
            String target = String.valueOf(vol);
            if (!target.equals(SystemProperties.get(PROP_MUSIC_VOL, ""))) {
                SystemProperties.set(PROP_MUSIC_VOL, target);
            }
        } catch (Exception e) {
            Log.w(TAG, "Failed to set " + PROP_MUSIC_VOL, e);
        }
    }

    private boolean isInCallOrRingtone() {
        int mode = mAudioManager.getMode();
        return mode == AudioManager.MODE_IN_CALL
                || mode == AudioManager.MODE_IN_COMMUNICATION
                || mode == AudioManager.MODE_RINGTONE;
    }

    private boolean isExternalOutputConnected() {
        AudioDeviceInfo[] devices = mAudioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS);
        for (AudioDeviceInfo dev : devices) {
            switch (dev.getType()) {
                case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
                case AudioDeviceInfo.TYPE_USB_HEADSET:
                case AudioDeviceInfo.TYPE_USB_DEVICE:
                case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
                case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                case AudioDeviceInfo.TYPE_BLE_HEADSET:
                case AudioDeviceInfo.TYPE_BLE_SPEAKER:
                case AudioDeviceInfo.TYPE_HEARING_AID:
                case AudioDeviceInfo.TYPE_LINE_ANALOG:
                case AudioDeviceInfo.TYPE_LINE_DIGITAL:
                case AudioDeviceInfo.TYPE_HDMI:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    private void updateSpeakerDsp() {
        updateSpeakerDsp(mAudioManager.getStreamVolume(AudioManager.STREAM_MUSIC));
    }

    private synchronized void updateSpeakerDsp(int streamMusicVol) {
        boolean wantEnable = !isInCallOrRingtone() && !isExternalOutputConnected();
        syncMusicVolume(wantEnable ? streamMusicVol : -1);

        if (wantEnable == mDspEnabled && (mDp != null || !wantEnable)) {
            return;
        }
        try {
            if (wantEnable) {
                if (mDp == null) {
                    mDp = createSpeakerDsp();
                }
                if (mDp != null) {
                    mDp.setEnabled(true);
                    mDspEnabled = true;
                    Log.i(TAG, "Per-channel speaker DSP enabled");
                }
            } else {
                if (mDp != null) {
                    mDp.setEnabled(false);
                }
                mDspEnabled = false;
                Log.i(TAG, "Per-channel speaker DSP bypassed (external audio or call)");
            }
        } catch (Exception e) {
            Log.e(TAG, "Error updating DynamicsProcessing", e);
            if (mDp != null) {
                try { mDp.release(); } catch (Exception ignored) {}
                mDp = null;
            }
            mDspEnabled = false;
        }
    }

    private DynamicsProcessing createSpeakerDsp() {
        DynamicsProcessing.Config cfg = new DynamicsProcessing.Config.Builder(
                DynamicsProcessing.VARIANT_FAVOR_FREQUENCY_RESOLUTION,
                2,
                true, 8,
                true, 3,
                false, 0,
                true
        ).build();

        DynamicsProcessing dp = new DynamicsProcessing(100, 0, cfg);

        DynamicsProcessing.Eq eqL = new DynamicsProcessing.Eq(true, true, 8);
        for (int i = 0; i < 8; i++) {
            eqL.setBand(i, new DynamicsProcessing.EqBand(true, CUTOFFS[i], LEFT_TWEETER_EQ[i]));
        }
        dp.setPreEqByChannelIndex(0, eqL);

        DynamicsProcessing.Mbc mbcL = new DynamicsProcessing.Mbc(true, true, 3);
        mbcL.setBand(0, new DynamicsProcessing.MbcBand(true, 420f, 5f, 50f, 4.0f, -20f, 6f, -90f, 1f, 0f, -6f));
        mbcL.setBand(1, new DynamicsProcessing.MbcBand(true, 3500f, 3f, 60f, 2.2f, -16f, 6f, -90f, 1f, +2.0f, +2.0f));
        mbcL.setBand(2, new DynamicsProcessing.MbcBand(true, 16000f, 2f, 50f, 2.0f, -16f, 6f, -90f, 1f, +2.0f, +2.5f));
        dp.setMbcByChannelIndex(0, mbcL);

        dp.setLimiterByChannelIndex(0, new DynamicsProcessing.Limiter(true, true, 0, 1f, 50f, 10f, -1.0f, +2.0f));

        DynamicsProcessing.Eq eqR = new DynamicsProcessing.Eq(true, true, 8);
        for (int i = 0; i < 8; i++) {
            eqR.setBand(i, new DynamicsProcessing.EqBand(true, CUTOFFS[i], RIGHT_WOOFER_EQ[i]));
        }
        dp.setPreEqByChannelIndex(1, eqR);

        DynamicsProcessing.Mbc mbcR = new DynamicsProcessing.Mbc(true, true, 3);
        mbcR.setBand(0, new DynamicsProcessing.MbcBand(true, 260f, 5f, 80f, 3.0f, -18f, 6f, -90f, 1f, +3.5f, +2.5f));
        mbcR.setBand(1, new DynamicsProcessing.MbcBand(true, 2500f, 4f, 60f, 1.8f, -14f, 6f, -90f, 1f, 0f, 0f));
        mbcR.setBand(2, new DynamicsProcessing.MbcBand(true, 16000f, 2f, 50f, 1.8f, -14f, 6f, -90f, 1f, +1.0f, +1.0f));
        dp.setMbcByChannelIndex(1, mbcR);

        dp.setLimiterByChannelIndex(1, new DynamicsProcessing.Limiter(true, true, 0, 2f, 60f, 10f, -1.0f, 0.0f));
        return dp;
    }
}
