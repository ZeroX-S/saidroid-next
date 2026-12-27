package org.saildroid.ime;

import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.inputmethodservice.InputMethodService;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.widget.FrameLayout;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import org.json.JSONObject;

/**
 * Pure-Java Android InputMethodService bridging SailDroid high-API container slots
 * to Sailfish OS's native Maliit system keyboard over /run/ime/saildroid_ime.sock.
 */
public final class SailDroidHostImeService extends InputMethodService {
  private static final String SOCKET_PATH = "/run/ime/saildroid_ime.sock";
  private static final int QT_KEY_PRESS = 6;
  private static final int QT_KEY_ESCAPE = 0x01000000;
  private static final int QT_KEY_TAB = 0x01000001;
  private static final int QT_KEY_BACKSPACE = 0x01000003;
  private static final int QT_KEY_RETURN = 0x01000004;
  private static final int QT_KEY_ENTER = 0x01000005;
  private static final int QT_KEY_DELETE = 0x01000007;
  private static final int QT_KEY_LEFT = 0x01000012;
  private static final int QT_KEY_UP = 0x01000013;
  private static final int QT_KEY_RIGHT = 0x01000014;
  private static final int QT_KEY_DOWN = 0x01000015;

  private final Handler mainHandler = new Handler(Looper.getMainLooper());
  private final ExecutorService ioWriter = Executors.newSingleThreadExecutor();
  private final Object sockLock = new Object();
  private LocalSocket socket;
  private OutputStream sockOut;
  private volatile boolean destroyed;
  private volatile boolean inputViewShowing;
  private Thread readerThread;
  private View spacerView;
  private int maliitHeightPx;

  @Override
  public void onCreate() {
    setTheme(android.R.style.Theme_Translucent_NoTitleBar);
    super.onCreate();
    destroyed = false;
    readerThread = new Thread(this::runSocketLoop, "sd-maliit-reader");
    readerThread.setDaemon(true);
    readerThread.start();
  }

  @Override
  public void onDestroy() {
    destroyed = true;
    sendCmdQuiet("hide", null);
    closeSocket();
    ioWriter.shutdownNow();
    super.onDestroy();
  }

  @Override
  public boolean onEvaluateInputViewShown() {
    super.onEvaluateInputViewShown();
    return true;
  }

  @Override
  public boolean onEvaluateFullscreenMode() {
    return false;
  }

  private void makeWindowTransparent() {
    try {
      if (getWindow() != null && getWindow().getWindow() != null) {
        Window w = getWindow().getWindow();
        w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        w.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        w.setFormat(PixelFormat.TRANSLUCENT);
        View decor = w.getDecorView();
        if (decor != null) decor.setBackgroundColor(Color.TRANSPARENT);
      }
    } catch (Throwable ignored) {
    }
  }

  @Override
  public View onCreateInputView() {
    makeWindowTransparent();
    FrameLayout root = new FrameLayout(this);
    root.setBackgroundColor(Color.TRANSPARENT);
    spacerView = new View(this);
    spacerView.setBackgroundColor(Color.TRANSPARENT);
    root.addView(spacerView, new FrameLayout.LayoutParams(
        ViewGroup.LayoutParams.MATCH_PARENT, Math.max(0, maliitHeightPx)));
    return root;
  }

  @Override
  public void onComputeInsets(Insets outInsets) {
    super.onComputeInsets(outInsets);
    // Keep touchableRegion empty so Sailfish OS Maliit overlay receives 100% of keyboard
    // touches while Android apps still get the exact Maliit height for adjustResize/pan.
    outInsets.contentTopInsets = 0;
    outInsets.visibleTopInsets = 0;
    outInsets.touchableInsets = Insets.TOUCHABLE_INSETS_REGION;
    outInsets.touchableRegion.setEmpty();
  }

  @Override
  public void onStartInputView(EditorInfo info, boolean restarting) {
    super.onStartInputView(info, restarting);
    makeWindowTransparent();
    inputViewShowing = true;
    sendEditorState("show", info, true);
  }

  @Override
  public void onStartInput(EditorInfo attribute, boolean restarting) {
    super.onStartInput(attribute, restarting);
    if (inputViewShowing && attribute != null && attribute.inputType != InputType.TYPE_NULL) {
      sendEditorState("update", attribute, true);
    }
  }

  @Override
  public void onUpdateSelection(int oldSelStart, int oldSelEnd, int newSelStart, int newSelEnd,
                                int candidatesStart, int candidatesEnd) {
    super.onUpdateSelection(oldSelStart, oldSelEnd, newSelStart, newSelEnd,
        candidatesStart, candidatesEnd);
    if (inputViewShowing) {
      sendEditorState("update", getCurrentInputEditorInfo(), false);
    }
  }

  @Override
  public void onFinishInputView(boolean finishingInput) {
    super.onFinishInputView(finishingInput);
    inputViewShowing = false;
    updateSpacerHeight(0);
    sendCmdQuiet("hide", null);
  }

  @Override
  public void onWindowHidden() {
    super.onWindowHidden();
    if (inputViewShowing) {
      inputViewShowing = false;
      updateSpacerHeight(0);
      sendCmdQuiet("hide", null);
    }
  }

  private void updateSpacerHeight(int h) {
    int clamped = Math.max(0, Math.min(h, 1600));
    if (clamped == maliitHeightPx) return;
    maliitHeightPx = clamped;
    if (spacerView != null) {
      ViewGroup.LayoutParams lp = spacerView.getLayoutParams();
      if (lp != null) {
        lp.height = clamped;
        spacerView.setLayoutParams(lp);
      }
    }
  }

  private void sendEditorState(String op, EditorInfo info, boolean focusChanged) {
    try {
      JSONObject j = new JSONObject();
      j.put("op", op);
      j.put("focusChanged", focusChanged);
      int inputType = (info != null) ? info.inputType : InputType.TYPE_CLASS_TEXT;
      j.put("inputType", inputType);
      boolean autoCap = (inputType & (InputType.TYPE_TEXT_FLAG_CAP_SENTENCES
          | InputType.TYPE_TEXT_FLAG_CAP_WORDS | InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS)) != 0;
      j.put("autoCap", autoCap);
      j.put("enterEnabled", true);
      if (info != null && info.actionLabel != null && info.actionLabel.length() > 0) {
        j.put("actionLabel", info.actionLabel.toString());
      }
      InputConnection ic = getCurrentInputConnection();
      if (ic != null) {
        CharSequence before = ic.getTextBeforeCursor(128, 0);
        CharSequence after = ic.getTextAfterCursor(128, 0);
        String b = (before != null) ? before.toString() : "";
        String a = (after != null) ? after.toString() : "";
        j.put("surrounding", b + a);
        j.put("cursor", b.length());
        j.put("anchor", b.length());
      }
      sendJsonAsync(j);
    } catch (Throwable ignored) {
    }
  }

  private void sendCmdQuiet(String op, JSONObject extra) {
    try {
      JSONObject j = (extra != null) ? extra : new JSONObject();
      j.put("op", op);
      sendJsonAsync(j);
    } catch (Throwable ignored) {
    }
  }

  private void sendJsonAsync(final JSONObject j) {
    final byte[] payload = (j.toString() + "\n").getBytes(StandardCharsets.UTF_8);
    try {
      ioWriter.execute(() -> {
        synchronized (sockLock) {
          if (sockOut == null) return;
          try {
            sockOut.write(payload);
            sockOut.flush();
          } catch (Throwable e) {
            closeSocketLocked();
          }
        }
      });
    } catch (Throwable ignored) {
    }
  }

  private void closeSocket() {
    synchronized (sockLock) {
      closeSocketLocked();
    }
  }

  private void closeSocketLocked() {
    if (sockOut != null) {
      try { sockOut.close(); } catch (Throwable ignored) {}
      sockOut = null;
    }
    if (socket != null) {
      try { socket.close(); } catch (Throwable ignored) {}
      socket = null;
    }
  }

  private void runSocketLoop() {
    while (!destroyed) {
      LocalSocket s = null;
      try {
        s = new LocalSocket();
        s.connect(new LocalSocketAddress(SOCKET_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
        synchronized (sockLock) {
          socket = s;
          sockOut = s.getOutputStream();
        }
        if (inputViewShowing) {
          mainHandler.post(() -> {
            if (inputViewShowing) sendEditorState("show", getCurrentInputEditorInfo(), true);
          });
        }
        BufferedReader br = new BufferedReader(
            new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
        String line;
        while (!destroyed && (line = br.readLine()) != null) {
          if (line.isEmpty()) continue;
          final String msg = line;
          mainHandler.post(() -> handleHostEvent(msg));
        }
      } catch (Throwable ignored) {
      } finally {
        closeSocket();
      }
      if (!destroyed) {
        try { Thread.sleep(500); } catch (InterruptedException ignored) {}
      }
    }
  }

  private void handleHostEvent(String raw) {
    try {
      JSONObject ev = new JSONObject(raw);
      String op = ev.optString("op", "");
      InputConnection ic = getCurrentInputConnection();
      if ("commit".equals(op)) {
        if (ic == null) return;
        String text = ev.optString("text", "");
        int replaceStart = ev.optInt("start", 0);
        int replaceLen = ev.optInt("len", 0);
        if (replaceLen > 0) {
          int beforeDel = Math.max(0, -replaceStart);
          int afterDel = Math.max(0, replaceLen - beforeDel);
          ic.deleteSurroundingText(beforeDel, afterDel);
        }
        ic.commitText(text, 1);
      } else if ("preedit".equals(op)) {
        if (ic == null) return;
        String text = ev.optString("text", "");
        if (text.isEmpty()) {
          ic.finishComposingText();
        } else {
          ic.setComposingText(text, 1);
        }
      } else if ("key".equals(op)) {
        if (ic == null) return;
        int type = ev.optInt("type", QT_KEY_PRESS);
        if (type != QT_KEY_PRESS && type != 0) return;
        int key = ev.optInt("key", 0);
        String text = ev.optString("text", "");
        if (key == QT_KEY_BACKSPACE) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_DEL);
        } else if (key == QT_KEY_DELETE) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_FORWARD_DEL);
        } else if (key == QT_KEY_RETURN || key == QT_KEY_ENTER) {
          handleReturnKey(ic);
        } else if (key == QT_KEY_TAB) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_TAB);
        } else if (key == QT_KEY_LEFT) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_DPAD_LEFT);
        } else if (key == QT_KEY_UP) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_DPAD_UP);
        } else if (key == QT_KEY_RIGHT) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_DPAD_RIGHT);
        } else if (key == QT_KEY_DOWN) {
          sendDownUpKeyEvents(KeyEvent.KEYCODE_DPAD_DOWN);
        } else if (key == QT_KEY_ESCAPE) {
          requestHideSelf(0);
        } else if (!text.isEmpty() && text.charAt(0) >= 0x20) {
          ic.commitText(text, 1);
        }
      } else if ("area".equals(op)) {
        int h = ev.optInt("h", 0);
        updateSpacerHeight(h);
      } else if ("im_hide".equals(op) || "activation_lost".equals(op)) {
        inputViewShowing = false;
        updateSpacerHeight(0);
        requestHideSelf(0);
      }
    } catch (Throwable ignored) {
    }
  }

  private void handleReturnKey(InputConnection ic) {
    EditorInfo info = getCurrentInputEditorInfo();
    if (info != null) {
      boolean multiLine = (info.inputType & InputType.TYPE_TEXT_FLAG_MULTI_LINE) != 0;
      int action = info.imeOptions & EditorInfo.IME_MASK_ACTION;
      boolean noEnterAction = (info.imeOptions & EditorInfo.IME_FLAG_NO_ENTER_ACTION) != 0;
      if (!multiLine && !noEnterAction && action != EditorInfo.IME_ACTION_NONE
          && action != EditorInfo.IME_ACTION_UNSPECIFIED) {
        if (ic.performEditorAction(action)) return;
      }
    }
    sendDownUpKeyEvents(KeyEvent.KEYCODE_ENTER);
  }
}
