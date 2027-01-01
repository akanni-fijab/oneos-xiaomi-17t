package com.oneos.qstiles;

import android.content.ContentResolver;
import android.database.ContentObserver;
import android.graphics.drawable.Icon;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public final class MobileDataTileService extends TileService {
    private ContentObserver mObserver;

    private String getGlobal(String key, String def) {
        try {
            String v = Settings.Global.getString(getContentResolver(), key);
            return (v != null && !v.isEmpty()) ? v : def;
        } catch (Throwable t) {
            return def;
        }
    }

    private void refreshTile() {
        Tile tile = getQsTile();
        if (tile == null) return;
        boolean avail = "1".equals(getGlobal("oneos_data_available", "1"));
        boolean on = "1".equals(getGlobal("oneos_data_enabled", "0"));
        boolean conn = "1".equals(getGlobal("oneos_data_connected", "0"));
        String simTag = OneosNetClient.formatSimType(getGlobal("oneos_sim_type", ""));
        String suffix = simTag.isEmpty() ? "" : (" \u2022 " + simTag);

        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_cell));
        tile.setLabel("Mobile data");
        if (!avail) {
            tile.setState(Tile.STATE_UNAVAILABLE);
            tile.setSubtitle("No data" + suffix);
        } else if (conn) {
            tile.setState(Tile.STATE_ACTIVE);
            tile.setSubtitle("Connected" + suffix);
        } else if (on) {
            tile.setState(Tile.STATE_ACTIVE);
            tile.setSubtitle("On" + suffix);
        } else {
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle("Off" + suffix);
        }
        tile.updateTile();
    }

    @Override
    public void onStartListening() {
        super.onStartListening();
        if (mObserver == null) {
            mObserver = new ContentObserver(new Handler(Looper.getMainLooper())) {
                @Override
                public void onChange(boolean selfChange) {
                    refreshTile();
                }
            };
            try {
                ContentResolver cr = getContentResolver();
                cr.registerContentObserver(Settings.Global.getUriFor("oneos_net_seq"), false, mObserver);
            } catch (Throwable ignored) {}
        }
        refreshTile();
    }

    @Override
    public void onStopListening() {
        if (mObserver != null) {
            try {
                getContentResolver().unregisterContentObserver(mObserver);
            } catch (Throwable ignored) {}
            mObserver = null;
        }
        super.onStopListening();
    }

    @Override
    public void onClick() {
        super.onClick();
        if (!"1".equals(getGlobal("oneos_data_available", "1"))) return;
        Tile tile = getQsTile();
        final boolean curOn = "1".equals(getGlobal("oneos_data_enabled", "0"));
        final String next = curOn ? "0" : "1";
        String simTag = OneosNetClient.formatSimType(getGlobal("oneos_sim_type", ""));
        String suffix = simTag.isEmpty() ? "" : (" \u2022 " + simTag);
        if (tile != null) {
            tile.setState(!curOn ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
            tile.setSubtitle((!curOn ? "Turning on" : "Off") + suffix);
            tile.updateTile();
        }
        new Thread(() -> {
            String reply = OneosNetClient.send(getApplicationContext(), "SET_DATA " + next);
            if (reply == null || !reply.startsWith("OK ")) {
                try {
                    Settings.Secure.putString(getContentResolver(), "oneos_net_cmd",
                            "data:" + next + ":" + System.currentTimeMillis());
                } catch (Throwable ignored) {}
            }
        }).start();
    }
}
