// SPDX-License-Identifier: Apache-2.0
package org.lineageos.settings.device.dac;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Handler;
import android.os.Looper;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import android.widget.Toast;

// Matches the LineageOS 22 tile states; the backend is the mainline ALSA HAL.
public final class QuadDACTileService extends TileService {
    private Controls controls;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean dacReady;
    private boolean receiverRegistered;
    private boolean deviceCallbackRegistered;
    private boolean serverCallbackRegistered;
    private final Runnable update = new Runnable() {
        @Override public void run() {
            refresh();
            if (!dacReady) handler.postDelayed(this, 2000);
        }
    };
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent i) { refresh(); }
    };
    private final AudioDeviceCallback deviceCallback = new AudioDeviceCallback() {
        @Override public void onAudioDevicesAdded(AudioDeviceInfo[] addedDevices) { refresh(); }
        @Override public void onAudioDevicesRemoved(AudioDeviceInfo[] removedDevices) { refresh(); }
    };
    private final AudioManager.AudioServerStateCallback serverCallback =
            new AudioManager.AudioServerStateCallback() {
                @Override public void onAudioServerDown() { dacReady = false; refresh(); }
                @Override public void onAudioServerUp() {
                    if (controls != null) controls.restore();
                    handler.removeCallbacks(update);
                    handler.post(update);
                }
            };
    @Override public void onStartListening() {
        if (receiverRegistered || deviceCallbackRegistered || serverCallbackRegistered) {
            onStopListening();
        }
        controls = new Controls(this);
        dacReady = false;
        registerReceiver(receiver, new IntentFilter(Intent.ACTION_HEADSET_PLUG),
                Context.RECEIVER_EXPORTED);
        receiverRegistered = true;
        controls.audio.registerAudioDeviceCallback(deviceCallback, handler);
        deviceCallbackRegistered = true;
        try {
            controls.audio.clearAudioServerStateCallback();
            controls.audio.setAudioServerStateCallback(getMainExecutor(), serverCallback);
            serverCallbackRegistered = true;
        } catch (IllegalStateException | SecurityException ignored) {
            serverCallbackRegistered = false;
        }
        handler.post(update);
    }
    @Override public void onStopListening() {
        handler.removeCallbacks(update);
        if (controls != null) {
            if (serverCallbackRegistered) {
                try {
                    controls.audio.clearAudioServerStateCallback();
                } catch (SecurityException ignored) {}
                serverCallbackRegistered = false;
            }
            if (deviceCallbackRegistered) {
                controls.audio.unregisterAudioDeviceCallback(deviceCallback);
                deviceCallbackRegistered = false;
            }
        }
        if (receiverRegistered) {
            try {
                unregisterReceiver(receiver);
            } catch (IllegalArgumentException ignored) {}
            receiverRegistered = false;
        }
    }
    private void refresh() {
        Tile tile = getQsTile();
        if (tile == null) return;
        if (!dacReady) dacReady = controls.available();
        boolean ready = dacReady && controls.wired();
        boolean enabled = controls.enabled();
        tile.setState(!ready ? Tile.STATE_UNAVAILABLE
                : enabled ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        tile.setLabel(getString(!ready ? R.string.quad_dac_unavail
                : enabled ? R.string.quad_dac_on : R.string.quad_dac_off));
        tile.updateTile();
    }
    @Override public void onClick() {
        if (controls == null) controls = new Controls(this);
        if (!controls.available() || !controls.wired()) { refresh(); return; }
        if (!controls.setEnabled(!controls.enabled()))
            Toast.makeText(this, R.string.hardware_error, Toast.LENGTH_SHORT).show();
        refresh();
    }
}
