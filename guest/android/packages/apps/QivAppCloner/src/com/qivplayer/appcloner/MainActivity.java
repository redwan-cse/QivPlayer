// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.appcloner;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.pm.UserInfo;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.UserHandle;
import android.os.UserManager;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * Native Android 16 App Cloner backed by USER_TYPE_PROFILE_CLONE.
 * Zero binary patching, zero hooking, zero background polling.
 */
public final class MainActivity extends Activity {
    private static final String TAG = "QivAppCloner";

    private static final class AppRow {
        final String packageName;
        final String label;
        boolean cloned;

        AppRow(String packageName, String label, boolean cloned) {
            this.packageName = packageName;
            this.label = label;
            this.cloned = cloned;
        }
    }

    private static final class RowViewHolder {
        TextView title;
        TextView sub;
        Button btn;
    }

    private UserManager mUserManager;
    private PackageManager mPackageManager;
    private TextView mHeaderText;
    private final List<AppRow> mRows = new ArrayList<>();
    private BaseAdapter mAdapter;
    private int mCloneUserId = UserHandle.USER_NULL;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mUserManager = getSystemService(UserManager.class);
        mPackageManager = getPackageManager();

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.parseColor("#F5F7FA"));
        int pad = dp(16);
        root.setPadding(pad, pad, pad, pad);

        mHeaderText = new TextView(this);
        mHeaderText.setTextSize(15f);
        mHeaderText.setTextColor(Color.parseColor("#334155"));
        mHeaderText.setPadding(0, 0, 0, dp(12));
        root.addView(mHeaderText);

        ListView listView = new ListView(this);
        listView.setDividerHeight(dp(8));
        mAdapter = new BaseAdapter() {
            @Override
            public int getCount() {
                return mRows.size();
            }

            @Override
            public Object getItem(int position) {
                return mRows.get(position);
            }

            @Override
            public long getItemId(int position) {
                return position;
            }

            @Override
            public View getView(int position, View convertView, ViewGroup parent) {
                AppRow row = mRows.get(position);
                LinearLayout card;
                RowViewHolder vh;
                if (convertView instanceof LinearLayout && convertView.getTag() instanceof RowViewHolder) {
                    card = (LinearLayout) convertView;
                    vh = (RowViewHolder) convertView.getTag();
                } else {
                    card = new LinearLayout(MainActivity.this);
                    card.setOrientation(LinearLayout.HORIZONTAL);
                    card.setGravity(Gravity.CENTER_VERTICAL);
                    card.setBackgroundColor(Color.WHITE);
                    card.setPadding(dp(14), dp(12), dp(14), dp(12));

                    LinearLayout textCol = new LinearLayout(MainActivity.this);
                    textCol.setOrientation(LinearLayout.VERTICAL);
                    LinearLayout.LayoutParams textParams =
                            new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                    textCol.setLayoutParams(textParams);

                    vh = new RowViewHolder();
                    vh.title = new TextView(MainActivity.this);
                    vh.title.setTextSize(16f);
                    vh.title.setTextColor(Color.parseColor("#0F172A"));
                    textCol.addView(vh.title);

                    vh.sub = new TextView(MainActivity.this);
                    vh.sub.setTextSize(12f);
                    textCol.addView(vh.sub);
                    card.addView(textCol);

                    vh.btn = new Button(MainActivity.this);
                    card.addView(vh.btn);
                    card.setTag(vh);
                }

                vh.title.setText(row.label);
                vh.sub.setText(row.cloned ? (row.packageName + " (Cloned)") : row.packageName);
                vh.sub.setTextColor(Color.parseColor(row.cloned ? "#15803D" : "#64748B"));
                vh.btn.setText(row.cloned ? "Remove" : "Clone");
                vh.btn.setOnClickListener(v -> {
                    if (row.cloned) {
                        unclonePackage(row.packageName);
                    } else {
                        clonePackage(row.packageName);
                    }
                    refreshState();
                });
                return card;
            }
        };
        listView.setAdapter(mAdapter);
        root.addView(listView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        setContentView(root);
        refreshState();

        String requestedPkg = getIntent() != null ? getIntent().getStringExtra("clone_package") : null;
        if (requestedPkg != null && !requestedPkg.isEmpty()) {
            clonePackage(requestedPkg);
            refreshState();
        }
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private int findCloneProfileId() {
        List<UserInfo> profiles = mUserManager.getProfiles(UserHandle.myUserId());
        if (profiles != null) {
            for (UserInfo info : profiles) {
                if (UserManager.USER_TYPE_PROFILE_CLONE.equals(info.userType)) {
                    return info.id;
                }
            }
        }
        return UserHandle.USER_NULL;
    }

    private int ensureCloneProfile() {
        int existing = findCloneProfileId();
        if (existing != UserHandle.USER_NULL) {
            startCloneUser(existing);
            return existing;
        }
        UserInfo created = mUserManager.createProfileForUser(
                "QivClone",
                UserManager.USER_TYPE_PROFILE_CLONE,
                0,
                UserHandle.myUserId());
        if (created == null) {
            Log.e(TAG, "createProfileForUser(USER_TYPE_PROFILE_CLONE) returned null");
            return UserHandle.USER_NULL;
        }
        startCloneUser(created.id);
        return created.id;
    }

    private void startCloneUser(int userId) {
        try {
            ActivityManager.getService().startUserInBackground(userId);
        } catch (Exception e) {
            Log.w(TAG, "Failed starting clone user " + userId, e);
        }
    }

    private void clonePackage(String packageName) {
        int cloneId = ensureCloneProfile();
        if (cloneId == UserHandle.USER_NULL) {
            Toast.makeText(this, "Unable to create Android clone profile", Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            int res = mPackageManager.installExistingPackageAsUser(packageName, cloneId);
            Log.i(TAG, "Cloned " + packageName + " into user " + cloneId + " (rc=" + res + ")");
            if (res == PackageManager.INSTALL_SUCCEEDED) {
                Toast.makeText(this, "Cloned " + packageName, Toast.LENGTH_SHORT).show();
            } else {
                Toast.makeText(this, "Clone failed (rc=" + res + ")", Toast.LENGTH_SHORT).show();
            }
        } catch (Exception e) {
            Log.e(TAG, "Failed cloning " + packageName, e);
            Toast.makeText(this, "Clone failed: " + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private void unclonePackage(String packageName) {
        if (mCloneUserId == UserHandle.USER_NULL) {
            return;
        }
        try {
            mPackageManager.deletePackageAsUser(packageName, null, 0, mCloneUserId);
            Toast.makeText(this, "Removing clone of " + packageName, Toast.LENGTH_SHORT).show();
            new Handler(Looper.getMainLooper()).postDelayed(this::refreshState, 600L);
        } catch (Exception e) {
            Log.e(TAG, "Failed removing clone " + packageName, e);
            Toast.makeText(this, "Remove failed: " + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private void refreshState() {
        mCloneUserId = findCloneProfileId();
        Set<String> clonedPkgs = new HashSet<>();
        if (mCloneUserId != UserHandle.USER_NULL) {
            List<ApplicationInfo> clonedApps =
                    mPackageManager.getInstalledApplicationsAsUser(0, mCloneUserId);
            if (clonedApps != null) {
                for (ApplicationInfo ai : clonedApps) {
                    clonedPkgs.add(ai.packageName);
                }
            }
        }

        Intent launcher = new Intent(Intent.ACTION_MAIN);
        launcher.addCategory(Intent.CATEGORY_LAUNCHER);
        List<ResolveInfo> resolved = mPackageManager.queryIntentActivities(launcher, 0);
        Set<String> seen = new HashSet<>();
        mRows.clear();
        for (ResolveInfo ri : resolved) {
            if (ri.activityInfo == null) {
                continue;
            }
            String pkg = ri.activityInfo.packageName;
            if (pkg.equals(getPackageName()) || !seen.add(pkg)) {
                continue;
            }
            CharSequence lbl = ri.loadLabel(mPackageManager);
            mRows.add(new AppRow(pkg, lbl != null ? lbl.toString() : pkg, clonedPkgs.contains(pkg)));
        }
        Collections.sort(mRows, (a, b) -> a.label.compareToIgnoreCase(b.label));

        if (mCloneUserId == UserHandle.USER_NULL) {
            mHeaderText.setText("Clone Profile: Ready (created automatically on first Clone tap)");
        } else {
            mHeaderText.setText("Clone Profile active (user " + mCloneUserId + ") — "
                    + clonedPkgs.size() + " packages in profile");
        }
        mAdapter.notifyDataSetChanged();
    }
}
