package org.pangu.coreacceptance;

import android.app.Activity;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ExecutorService;

public final class SessionCheck extends Activity {
    static { System.loadLibrary("sessioncheck"); }
    private static final ExecutorService worker = Executors.newSingleThreadExecutor();
    private static native int check(String path, boolean sqlite, boolean reopen);

    private TextView jsonState, dbState, summary;
    private Button refresh;
    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }
    private TextView line(LinearLayout parent, String text, int size, int color, int space) {
        TextView v = new TextView(this);
        v.setText(text);
        v.setTextColor(color);
        v.setTextSize(size);
        v.setPadding(0, dp(space), 0, 0);
        parent.addView(v);
        return v;
    }
    private TextView card(LinearLayout parent, String name) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(18), dp(20), dp(18));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xffffffff);
        bg.setCornerRadius(dp(18));
        box.setBackground(bg);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = dp(14);
        parent.addView(box, lp);
        line(box, name, 20, 0xff152e32, 0);
        return line(box, "检查中…", 15, 0xff087464, 8);
    }
    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        ScrollView page = new ScrollView(this);
        page.setBackgroundColor(0xfff1f6f4);
        page.setOnApplyWindowInsetsListener((v, insets) -> {
            v.setPadding(insets.getSystemWindowInsetLeft(), insets.getSystemWindowInsetTop(),
                         insets.getSystemWindowInsetRight(), insets.getSystemWindowInsetBottom());
            return insets;
        });
        LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(dp(24), dp(34), dp(24), dp(32));
        page.addView(body);
        line(body, "PanGu  /  Core", 18, 0xff087464, 0);
        line(body, "本地会话验收", 30, 0xff152e32, 16);
        line(body, Build.MODEL + "  ·  Android API " + Build.VERSION.SDK_INT +
             "  ·  arm64-v8a", 13, 0xff526767, 8);
        summary = line(body, "正在检查两种存储…", 18, 0xff152e32, 28);
        jsonState = card(body, "JSONL");
        dbState = card(body, "SQLite");
        line(body, "首次运行会取消一次工具调用，再恢复会话并保存模拟回复。重新打开应用可核对两份记录。全程离线。", 15, 0xff526767, 22);
        refresh = new Button(this);
        refresh.setText("重新读取会话");
        refresh.setOnClickListener(v -> runCheck(true));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, dp(56));
        lp.topMargin = dp(24);
        body.addView(refresh, lp);
        setContentView(page);
        runCheck(getIntent().getBooleanExtra("reopen", false));
    }
    private void runCheck(boolean requireSaved) {
        refresh.setEnabled(false);
        File base = getFilesDir();
        worker.execute(() -> {
            boolean reopen = requireSaved || new File(base, "created").exists();
            int json = check(new File(base, "会话 one.jsonl").getPath(), false, reopen);
            int db = check(new File(base, "会话 two.db").getPath(), true, reopen);
            String result = json == 0 && db == 0 ? "PASS JSONL SQLite" : "FAIL " + json + " " + db;
            File receipt = new File(base, reopen ? "reopened" : "created");
            try (FileOutputStream out = new FileOutputStream(receipt)) {
                out.write(result.getBytes(StandardCharsets.UTF_8));
                out.getFD().sync();
            } catch (java.io.IOException e) {
                throw new IllegalStateException(e);
            }
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                String passed = reopen ? "已读回保存的回复  ·  saved reply" : "取消、恢复、保存与重开均通过";
                jsonState.setText(json == 0 ? passed : "检查失败，位置 " + json);
                dbState.setText(db == 0 ? passed : "检查失败，位置 " + db);
                summary.setText(json == 0 && db == 0 ? "两种存储均通过" : "会话检查未通过");
                refresh.setEnabled(true);
            });
        });
    }
}
