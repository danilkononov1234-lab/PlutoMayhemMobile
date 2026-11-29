/*
 * Entry activity. Plain Java, it never loads native code.
 *
 * Normally it starts MayhemActivity at once and closes. If the previous run
 * ended abnormally, it first shows what is known about it, so a user with only
 * a phone can send the details:
 *   - crash.txt     written by the native signal handler (android_crash.cpp),
 *                   by the Java uncaught-exception handler, or by SDL_main when
 *                   the host main() returned an error;
 *   - session.running  left behind when the app died in the foreground without
 *                   any of the above (killed, or a crash before the handlers);
 *   - mayhem-log.txt  stderr of that run (last lines).
 * Showing this here, before libmain.so is loaded, keeps the report readable
 * even when the native side crashes immediately on every start.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

package io.github.cardzerostrum.mayhemport;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.nio.charset.StandardCharsets;

public class LauncherActivity extends Activity {

    static File logDir(Context c) {
        File d = c.getExternalFilesDir(null);
        return d != null ? d : c.getFilesDir();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        String version = "?";
        try {
            version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception ignored) {
        }
        final String report = takeReport(logDir(this), version);
        if (report == null) {
            startMayhem();
            return;
        }
        showReport(report);
    }

    private void startMayhem() {
        Intent i = new Intent(this, MayhemActivity.class);
        if (getIntent() != null && getIntent().getExtras() != null) i.putExtras(getIntent().getExtras());
        startActivity(i);
        finish();
    }

    private static String readText(File f) {
        try (FileInputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        } catch (Exception e) {
            return null;
        }
    }

    /* Collects the previous run's report and moves the files aside, or returns
     * null when the previous run ended normally. */
    static String takeReport(File dir, String version) {
        File crash = new File(dir, "crash.txt");
        File running = new File(dir, "session.running");
        if (!crash.exists() && !running.exists()) return null;

        StringBuilder sb = new StringBuilder();
        if (crash.exists()) {
            String c = readText(crash);
            sb.append(c != null ? c : "(crash.txt unreadable)\n");
            crash.renameTo(new File(dir, "crash-previous.txt"));
        } else {
            sb.append("The app closed unexpectedly (no crash report was written).\n");
        }
        running.delete();

        String log = readText(new File(dir, "mayhem-log.txt"));
        if (log != null) {
            String[] lines = log.split("\n");
            int from = Math.max(0, lines.length - 60);
            sb.append("\n--- log, last ").append(lines.length - from).append(" lines ---\n");
            for (int i = from; i < lines.length; i++) sb.append(lines[i]).append('\n');
        } else {
            sb.append("\n(no log file)\n");
        }
        sb.append("\nApp ").append(version).append(", Android ")
          .append(Build.VERSION.RELEASE).append(" (API ").append(Build.VERSION.SDK_INT)
          .append("), ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(", ").append(Build.SUPPORTED_ABIS[0]).append('\n');
        return sb.toString();
    }

    private void showReport(final String report) {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (12 * getResources().getDisplayMetrics().density);
        root.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("Mayhem Port stopped last time. Please send this report.");
        title.setTextSize(16);
        title.setPadding(0, 0, 0, pad);
        root.addView(title);

        ScrollView scroll = new ScrollView(this);
        TextView body = new TextView(this);
        body.setText(report);
        body.setTypeface(Typeface.MONOSPACE);
        body.setTextSize(11);
        body.setTextIsSelectable(true);
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        Button share = new Button(this);
        share.setText("Share");
        share.setOnClickListener(v -> {
            Intent send = new Intent(Intent.ACTION_SEND);
            send.setType("text/plain");
            send.putExtra(Intent.EXTRA_TEXT, report);
            startActivity(Intent.createChooser(send, "Send report"));
        });
        Button copy = new Button(this);
        copy.setText("Copy");
        copy.setOnClickListener(v -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("Mayhem report", report));
            Toast.makeText(this, "Copied", Toast.LENGTH_SHORT).show();
        });
        Button start = new Button(this);
        start.setText("Start");
        start.setOnClickListener(v -> startMayhem());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        buttons.addView(share, lp);
        buttons.addView(copy, lp);
        buttons.addView(start, lp);
        root.addView(buttons);

        setContentView(root);
    }
}
