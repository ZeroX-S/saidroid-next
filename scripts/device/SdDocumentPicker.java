import android.app.Activity;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Typeface;
import android.media.ThumbnailUtils;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.text.TextUtils;
import android.util.LruCache;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.GridView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;
import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.LinkedHashSet;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Local document and media selection with async thumbnail grid on Sailfish shared folders. */
public final class SdDocumentPicker extends Activity {
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final ExecutorService thumbPool = Executors.newFixedThreadPool(2);
    private final LruCache<String, Bitmap> thumbCache = new LruCache<String, Bitmap>(8 * 1024) {
        @Override protected int sizeOf(String key, Bitmap value) {
            return Math.max(1, value.getByteCount() / 1024);
        }
    };
    private final LinkedHashSet<File> selected = new LinkedHashSet<File>();
    private ArrayList<File> roots = new ArrayList<File>();
    private ArrayList<File> entries = new ArrayList<File>();
    private File folder;
    private Intent request;
    private ListView list;
    private GridView grid;
    private MediaGridAdapter gridAdapter;
    private TextView title;
    private Button toggleMode;
    private Button choose;
    private boolean multiple;
    private boolean preferGrid;
    private boolean gridMode;
    private boolean closed;
    private int generation;

    private static Intent request(Intent intent) {
        ComponentName component = intent.getComponent();
        if (Intent.ACTION_CHOOSER.equals(intent.getAction())
                && (component == null || new ComponentName(SdApkPackage.NAME, SdDocumentPicker.class.getName()).equals(component))
                && (intent.getPackage() == null || SdApkPackage.NAME.equals(intent.getPackage()))) {
            return intent.getParcelableExtra(Intent.EXTRA_INTENT);
        }
        return intent;
    }

    public static ResolveInfo resolve(Intent intent, String type) {
        Intent selected = request(intent);
        if (selected == null || !(Intent.ACTION_GET_CONTENT.equals(selected.getAction())
                || Intent.ACTION_OPEN_DOCUMENT.equals(selected.getAction()))) return null;
        ComponentName component = selected.getComponent();
        if (component != null && !new ComponentName(SdApkPackage.NAME, SdDocumentPicker.class.getName()).equals(component)) return null;
        if (selected.getPackage() != null && !SdApkPackage.NAME.equals(selected.getPackage())) return null;
        Set<String> categories = selected.getCategories();
        if (categories != null) for (String category : categories) {
            if (!Intent.CATEGORY_DEFAULT.equals(category) && !Intent.CATEGORY_OPENABLE.equals(category)) return null;
        }
        String mime = selected.getType() == null ? type : selected.getType();
        if (mime == null || mime.indexOf('/') <= 0) return null;
        ResolveInfo result = new ResolveInfo();
        result.activityInfo = activityInfo();
        result.isDefault = true;
        result.match = IntentFilter.MATCH_CATEGORY_TYPE;
        return result;
    }

    public static ActivityInfo activityInfo() {
        ActivityInfo info = new ActivityInfo();
        info.packageName = SdApkPackage.NAME;
        info.name = SdDocumentPicker.class.getName();
        info.processName = SdApkPackage.processName();
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.theme = android.R.style.Theme_Material_Light_NoActionBar;
        if (SdWindowHost.hardware()) info.flags |= ActivityInfo.FLAG_HARDWARE_ACCELERATED;
        info.enabled = true;
        info.exported = true;
        info.nonLocalizedLabel = "选择文件";
        return info;
    }

    private boolean isMediaRequest() {
        if (request == null) return false;
        String[] types = request.getStringArrayExtra(Intent.EXTRA_MIME_TYPES);
        if (types == null || types.length == 0) types = new String[]{request.getType()};
        for (String t : types) {
            if (t == null) continue;
            String low = t.toLowerCase(Locale.US);
            if (low.startsWith("image/") || low.startsWith("video/")) return true;
        }
        return false;
    }

    private static boolean isImageOrVideo(File file) {
        if (file == null || file.isDirectory()) return false;
        String mime = SdDocumentsProvider.mime(file);
        return mime != null && (mime.startsWith("image/") || mime.startsWith("video/"));
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        if (resolve(getIntent(), getIntent().getType()) == null) { finish(); return; }
        request = request(getIntent());
        multiple = request.getBooleanExtra(Intent.EXTRA_ALLOW_MULTIPLE, false);
        preferGrid = isMediaRequest();
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int padding = dp(12);
        content.setPadding(padding, padding, padding, padding);

        LinearLayout topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        Button back = new Button(this);
        back.setText("返回上级");
        back.setOnClickListener(view -> up());
        topBar.addView(back, new LinearLayout.LayoutParams(0, -2, 1f));
        toggleMode = new Button(this);
        toggleMode.setText("缩略图");
        toggleMode.setVisibility(View.GONE);
        toggleMode.setOnClickListener(view -> {
            preferGrid = !gridMode;
            applyViewMode();
        });
        topBar.addView(toggleMode);
        content.addView(topBar);

        title = new TextView(this);
        title.setPadding(dp(4), dp(6), dp(4), dp(6));
        title.setTextSize(16f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        content.addView(title);

        FrameLayout body = new FrameLayout(this);
        list = new ListView(this);
        list.setChoiceMode(multiple ? ListView.CHOICE_MODE_MULTIPLE : ListView.CHOICE_MODE_NONE);
        list.setOnItemClickListener((parent, view, position, id) -> select(position));
        body.addView(list, new FrameLayout.LayoutParams(-1, -1));

        grid = new GridView(this);
        grid.setNumColumns(3);
        grid.setHorizontalSpacing(dp(6));
        grid.setVerticalSpacing(dp(6));
        grid.setStretchMode(GridView.STRETCH_COLUMN_WIDTH);
        grid.setVisibility(View.GONE);
        grid.setOnItemClickListener((parent, view, position, id) -> select(position));
        gridAdapter = new MediaGridAdapter();
        grid.setAdapter(gridAdapter);
        body.addView(grid, new FrameLayout.LayoutParams(-1, -1));

        content.addView(body, new LinearLayout.LayoutParams(-1, 0, 1));

        LinearLayout bottomBar = new LinearLayout(this);
        bottomBar.setOrientation(LinearLayout.HORIZONTAL);
        choose = new Button(this);
        choose.setText("选择文件");
        choose.setEnabled(false);
        choose.setVisibility(multiple ? View.VISIBLE : View.GONE);
        choose.setOnClickListener(view -> complete());
        bottomBar.addView(choose, new LinearLayout.LayoutParams(0, -2, 1f));
        Button cancel = new Button(this);
        cancel.setText("取消");
        cancel.setOnClickListener(view -> finish());
        bottomBar.addView(cancel, new LinearLayout.LayoutParams(0, -2, 1f));
        content.addView(bottomBar);

        setContentView(content);
        try {
            roots = SdDocumentsProvider.roots();
            show(initialFolder());
            System.err.println("SDDOCUMENT=picker_opened|action=" + request.getAction()
                    + "|multiple=" + multiple + "|media_grid=" + preferGrid);
        } catch (IOException failure) {
            title.setText("无法读取共享位置");
            System.err.println("SDDOCUMENT=roots_failed|type=" + failure.getClass().getName());
        }
    }

    private File initialFolder() {
        Uri uri = request.getParcelableExtra(DocumentsContract.EXTRA_INITIAL_URI);
        if (uri == null || !"com.android.externalstorage.documents".equals(uri.getAuthority())) return null;
        try {
            String id = DocumentsContract.getDocumentId(uri);
            if (!id.startsWith("primary:")) return null;
            File directory = SdDocumentsProvider.checked(new File(System.getenv("EXTERNAL_STORAGE"), id.substring(8)));
            return directory.isDirectory() ? directory : null;
        } catch (IOException | IllegalArgumentException failure) { return null; }
    }

    private boolean matches(File file) {
        String[] types = request.getStringArrayExtra(Intent.EXTRA_MIME_TYPES);
        if (types == null || types.length == 0) types = new String[]{request.getType()};
        String actual = SdDocumentsProvider.mime(file);
        for (String type : types) if (type != null && ("*/*".equals(type) || actual.equals(type)
                || type.endsWith("/*") && actual.startsWith(type.substring(0, type.length() - 1)))) return true;
        return false;
    }

    private void applyViewMode() {
        boolean hasMedia = false;
        if (folder != null) {
            for (File f : entries) {
                if (isImageOrVideo(f)) { hasMedia = true; break; }
            }
        }
        toggleMode.setVisibility(hasMedia ? View.VISIBLE : View.GONE);
        gridMode = hasMedia && preferGrid;
        toggleMode.setText(gridMode ? "列表" : "缩略图");
        grid.setVisibility(gridMode ? View.VISIBLE : View.GONE);
        list.setVisibility(gridMode ? View.GONE : View.VISIBLE);
        if (gridMode) {
            gridAdapter.notifyDataSetChanged();
        } else {
            for (int index = 0; index < entries.size(); index++) {
                list.setItemChecked(index, selected.contains(entries.get(index)));
            }
        }
    }

    private void show(File directory) {
        folder = directory;
        final int current = ++generation;
        list.setEnabled(false);
        grid.setEnabled(false);
        title.setText(directory == null ? "共享位置" : directory.getName());
        worker.execute(() -> {
            ArrayList<File> found = new ArrayList<File>();
            String error = null;
            try {
                if (directory == null) found.addAll(roots);
                else {
                    File[] children = SdDocumentsProvider.checked(directory).listFiles();
                    if (children == null) throw new IOException("Cannot list shared directory");
                    if (children.length > 10000) throw new IOException("Shared directory has too many entries");
                    Arrays.sort(children, Comparator.comparing(File::isFile).thenComparing(File::getName, String.CASE_INSENSITIVE_ORDER));
                    for (File child : children) {
                        if (child.getName().startsWith(".")) continue;
                        try {
                            File file = SdDocumentsProvider.checked(child);
                            if (file.isDirectory() || file.isFile() && matches(file)) found.add(file);
                        } catch (IOException unavailable) { /* A removed or unreadable entry is omitted. */ }
                    }
                }
            } catch (IOException failure) { error = "无法读取文件夹"; }
            final String message = error;
            runOnUiThread(() -> {
                if (closed || current != generation) return;
                entries = found;
                ArrayList<String> labels = new ArrayList<String>();
                for (File file : entries) labels.add((file.isDirectory() ? "▸ " : "")
                        + (directory == null && file.getPath().equals(System.getenv("EXTERNAL_STORAGE")) ? "SailDroid 共享文件" : file.getName()));
                list.setAdapter(new ArrayAdapter<String>(this, multiple ? android.R.layout.simple_list_item_multiple_choice
                        : android.R.layout.simple_list_item_1, labels));
                for (int index = 0; index < entries.size(); index++) list.setItemChecked(index, selected.contains(entries.get(index)));
                list.setEnabled(true);
                grid.setEnabled(true);
                applyViewMode();
                if (message != null) title.setText(message);
                else if (entries.isEmpty()) title.setText(title.getText() + " · 没有匹配的文件");
            });
        });
    }

    private Bitmap decodeThumbnail(File file) {
        String path = file.getAbsolutePath();
        String mime = SdDocumentsProvider.mime(file);
        if (mime != null && mime.startsWith("video/")) {
            try {
                return ThumbnailUtils.createVideoThumbnail(path, MediaStore.Images.Thumbnails.MINI_KIND);
            } catch (Throwable ignored) {
                return null;
            }
        }
        try {
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeFile(path, bounds);
            if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
            int sample = 1;
            int target = 240;
            while ((bounds.outWidth / (sample * 2)) >= target && (bounds.outHeight / (sample * 2)) >= target) {
                sample *= 2;
            }
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inSampleSize = sample;
            opts.inPreferredConfig = Bitmap.Config.RGB_565;
            return BitmapFactory.decodeFile(path, opts);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private final class MediaGridAdapter extends BaseAdapter {
        @Override public int getCount() { return entries.size(); }
        @Override public Object getItem(int position) { return entries.get(position); }
        @Override public long getItemId(int position) { return position; }

        @Override public View getView(int position, View convertView, ViewGroup parent) {
            FrameLayout cell;
            ImageView thumb;
            TextView caption;
            TextView badge;
            if (convertView instanceof FrameLayout) {
                cell = (FrameLayout) convertView;
                thumb = (ImageView) cell.getChildAt(0);
                caption = (TextView) cell.getChildAt(1);
                badge = (TextView) cell.getChildAt(2);
            } else {
                int cellSize = Math.max(dp(100), (getResources().getDisplayMetrics().widthPixels - dp(40)) / 3);
                cell = new FrameLayout(SdDocumentPicker.this);
                cell.setLayoutParams(new GridView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, cellSize));
                cell.setBackgroundColor(Color.rgb(236, 240, 244));

                thumb = new ImageView(SdDocumentPicker.this);
                thumb.setScaleType(ImageView.ScaleType.CENTER_CROP);
                cell.addView(thumb, new FrameLayout.LayoutParams(-1, -1));

                caption = new TextView(SdDocumentPicker.this);
                caption.setBackgroundColor(Color.argb(145, 0, 0, 0));
                caption.setTextColor(Color.WHITE);
                caption.setTextSize(11f);
                caption.setSingleLine(true);
                caption.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                caption.setPadding(dp(4), dp(2), dp(4), dp(2));
                FrameLayout.LayoutParams capLp = new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM);
                cell.addView(caption, capLp);

                badge = new TextView(SdDocumentPicker.this);
                badge.setTextColor(Color.WHITE);
                badge.setTextSize(13f);
                badge.setTypeface(Typeface.DEFAULT_BOLD);
                badge.setGravity(Gravity.CENTER);
                badge.setPadding(dp(6), dp(2), dp(6), dp(2));
                FrameLayout.LayoutParams badgeLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.END);
                badgeLp.setMargins(dp(4), dp(4), dp(4), dp(4));
                cell.addView(badge, badgeLp);
            }

            final File file = entries.get(position);
            final String key = file.getAbsolutePath() + "@" + file.lastModified();
            boolean isSel = selected.contains(file);
            caption.setText(file.isDirectory() ? ("▸ " + file.getName()) : file.getName());
            if (isSel) {
                badge.setText("✓");
                badge.setBackgroundColor(Color.rgb(25, 118, 210));
                badge.setVisibility(View.VISIBLE);
            } else if (!file.isDirectory() && SdDocumentsProvider.mime(file).startsWith("video/")) {
                badge.setText("▶");
                badge.setBackgroundColor(Color.argb(170, 0, 0, 0));
                badge.setVisibility(View.VISIBLE);
            } else {
                badge.setVisibility(View.GONE);
            }

            thumb.setTag(key);
            if (file.isDirectory()) {
                thumb.setImageBitmap(null);
                cell.setBackgroundColor(Color.rgb(218, 228, 240));
            } else {
                cell.setBackgroundColor(Color.rgb(236, 240, 244));
                Bitmap cached = thumbCache.get(key);
                if (cached != null) {
                    thumb.setImageBitmap(cached);
                } else {
                    thumb.setImageBitmap(null);
                    final int reqGen = generation;
                    thumbPool.execute(() -> {
                        if (closed || reqGen != generation) return;
                        Bitmap decoded = decodeThumbnail(file);
                        if (decoded == null) return;
                        thumbCache.put(key, decoded);
                        runOnUiThread(() -> {
                            if (!closed && key.equals(thumb.getTag())) {
                                thumb.setImageBitmap(decoded);
                            }
                        });
                    });
                }
            }
            return cell;
        }
    }

    private void select(int position) {
        if (position < 0 || position >= entries.size()) return;
        File file = entries.get(position);
        if (file.isDirectory()) { show(file); return; }
        if (!multiple) { selected.add(file); complete(); return; }
        if (selected.contains(file)) selected.remove(file);
        else if (selected.size() < 256) selected.add(file);
        list.setItemChecked(position, selected.contains(file));
        if (gridMode) gridAdapter.notifyDataSetChanged();
        choose.setText("选择 (" + selected.size() + ")");
        choose.setEnabled(!selected.isEmpty());
    }

    private void complete() {
        if (selected.isEmpty()) return;
        try {
            boolean persistable = Intent.ACTION_OPEN_DOCUMENT.equals(request.getAction());
            ArrayList<Uri> uris = SdDocumentsProvider.grant(selected, persistable);
            Intent result = new Intent().setDataAndType(uris.get(0), SdDocumentsProvider.mime(selected.iterator().next()))
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            if (persistable) result.addFlags(Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            ClipData clip = new ClipData("Selected files", new String[]{"*/*"}, new ClipData.Item(uris.get(0)));
            for (int index = 1; index < uris.size(); index++) clip.addItem(new ClipData.Item(uris.get(index)));
            result.setClipData(clip);
            setResult(RESULT_OK, result);
            System.err.println("SDDOCUMENT=selection_completed|count=" + uris.size() + "|persistable=" + persistable);
            finish();
        } catch (IOException | RuntimeException failure) {
            title.setText("所选文件已不可用，请重新选择");
            selected.clear();
            choose.setEnabled(false);
            if (gridMode) gridAdapter.notifyDataSetChanged();
            System.err.println("SDDOCUMENT=selection_failed|type=" + failure.getClass().getName());
        }
    }

    private void up() {
        if (folder == null) { finish(); return; }
        show(roots.contains(folder) ? null : folder.getParentFile());
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (resolve(intent, intent.getType()) == null) return;
        setIntent(intent);
        request = request(intent);
        multiple = request.getBooleanExtra(Intent.EXTRA_ALLOW_MULTIPLE, false);
        preferGrid = isMediaRequest();
        selected.clear();
        list.setChoiceMode(multiple ? ListView.CHOICE_MODE_MULTIPLE : ListView.CHOICE_MODE_NONE);
        choose.setEnabled(false);
        choose.setText("选择文件");
        choose.setVisibility(multiple ? View.VISIBLE : View.GONE);
        show(initialFolder());
    }

    @Override public void onBackPressed() { up(); }
    @Override protected void onDestroy() {
        closed = true;
        worker.shutdownNow();
        thumbPool.shutdownNow();
        thumbCache.evictAll();
        super.onDestroy();
    }
}
