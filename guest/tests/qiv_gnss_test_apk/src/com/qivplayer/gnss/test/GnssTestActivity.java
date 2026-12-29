// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.gnss.test;

import android.app.Activity;
import android.content.Context;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Bundle;
import android.util.Log;

import java.io.FileInputStream;
import java.util.Locale;

public final class GnssTestActivity extends Activity {
    private static final String TAG = "QivGnssTest";
    private LocationManager locationManager;
    private int devOpenDenied = 0;
    private boolean registered = false;

    private final LocationListener listener = new LocationListener() {
        @Override
        public void onLocationChanged(Location loc) {
            Log.i(TAG, String.format(
                    Locale.US,
                    "QIV_GNSS_FIX lat=%.6f lon=%.6f alt=%.2f acc=%.2f dev_open_denied=%d",
                    loc.getLatitude(),
                    loc.getLongitude(),
                    loc.getAltitude(),
                    loc.getAccuracy(),
                    devOpenDenied));
        }

        @Override
        public void onProviderEnabled(String provider) {}

        @Override
        public void onProviderDisabled(String provider) {}
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Verify SELinux neverallow appdomain qiv_gnss_device + 0660 gps:gps blocks direct open.
        try (FileInputStream fis = new FileInputStream("/dev/qiv_gnss")) {
            devOpenDenied = 0;
            Log.e(TAG, "QIV_GNSS_SECURITY_FAIL: app unexpectedly opened /dev/qiv_gnss");
        } catch (Exception expected) {
            devOpenDenied = 1;
        }
        locationManager = (LocationManager) getSystemService(Context.LOCATION_SERVICE);
        if (locationManager == null) {
            Log.e(TAG, "QIV_GNSS_FAIL no LocationManager");
            return;
        }
        try {
            locationManager.requestLocationUpdates(LocationManager.GPS_PROVIDER, 250L, 0.0f, listener);
            registered = true;
            Log.i(TAG, "QIV_GNSS_STARTED dev_open_denied=" + devOpenDenied);
        } catch (SecurityException | IllegalArgumentException ex) {
            Log.e(TAG, "QIV_GNSS_FAIL requestLocationUpdates: " + ex.getMessage());
        }
    }

    @Override
    protected void onStop() {
        super.onStop();
        stopUpdates();
    }

    @Override
    protected void onDestroy() {
        stopUpdates();
        super.onDestroy();
    }

    private void stopUpdates() {
        if (registered && locationManager != null) {
            locationManager.removeUpdates(listener);
            registered = false;
            Log.i(TAG, "QIV_GNSS_STOPPED");
        }
    }
}
