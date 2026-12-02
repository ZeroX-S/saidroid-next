#!/usr/bin/env python3
"""Verify M6 Maliit IME anti-occlusion layout for RESIZE, UNSPECIFIED, PAN, Dialog, and BottomSheet windows."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


PROBE = r'''
import android.graphics.Rect;
import android.view.WindowManager;

public final class ImeInsetsPanProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        final int H = 2160;
        final int TOP = 72;
        final int KB = 720;

        Rect frame = new Rect();
        Rect content = new Rect();
        Rect visible = new Rect();

        // 1. Full-height Activity with ADJUST_RESIZE
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
        lp.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect full = new Rect(0, 0, 1080, H);
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(frame.equals(full), "Full RESIZE frame should stay full: " + frame);
        require(content.bottom == KB && visible.bottom == KB,
                "Full RESIZE insets mismatch: c=" + content.bottom + " v=" + visible.bottom);

        // 2. Full-height Activity with ADJUST_UNSPECIFIED (default 0x00) -> resize so input bars rise above Maliit
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == KB && visible.bottom == KB,
                "Full UNSPECIFIED should resize: c=" + content.bottom + " v=" + visible.bottom);

        // 3. Full-height Activity with ADJUST_PAN -> content untouched, visible inset triggers ViewRootImpl pan
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_PAN;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == 0 && visible.bottom == KB,
                "Full PAN mismatch: c=" + content.bottom + " v=" + visible.bottom);

        // 4. Full-height Activity with ADJUST_NOTHING -> untouched
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING;
        SdWindowSession.computeImeLayout(lp, full, H, TOP, KB, frame, content, visible);
        require(content.bottom == 0 && visible.bottom == 0, "ADJUST_NOTHING should leave insets zero");

        // 5. Floating BottomSheet Dialog (600px tall at bottom) -> shifts upward completely above Maliit
        WindowManager.LayoutParams sheet = new WindowManager.LayoutParams();
        sheet.type = WindowManager.LayoutParams.TYPE_APPLICATION;
        sheet.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
        sheet.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        Rect sheetBase = new Rect(0, 1560, 1080, 2160);
        SdWindowSession.computeImeLayout(sheet, sheetBase, H, TOP, KB, frame, content, visible);
        require(frame.top == 840 && frame.bottom == 1440,
                "BottomSheet should shift above Maliit: " + frame);
        require(content.bottom == 0 && visible.bottom == 0,
                "Cleared BottomSheet should have zero remaining overlap");

        // 6. Tall floating Dialog (1800px tall) -> clamped to topInset and reports remaining overlap
        Rect tallBase = new Rect(0, 360, 1080, 2160);
        SdWindowSession.computeImeLayout(sheet, tallBase, H, TOP, KB, frame, content, visible);
        require(frame.top == TOP && frame.bottom == TOP + 1800,
                "Tall dialog should clamp at topInset: " + frame);
        int expectedRemain = (TOP + 1800) - (H - KB);
        require(content.bottom == expectedRemain && visible.bottom == expectedRemain,
                "Tall dialog remaining overlap mismatch: " + content.bottom + " vs " + expectedRemain);

        // 7. Closing Maliit restores exact baseFrame
        SdWindowSession.computeImeLayout(sheet, sheetBase, H, TOP, 0, frame, content, visible);
        require(frame.equals(sheetBase) && content.bottom == 0 && visible.bottom == 0,
                "Closing Maliit did not restore baseFrame: " + frame);

        // 8. Non-focusable toast/overlay is never shifted
        WindowManager.LayoutParams toast = new WindowManager.LayoutParams();
        toast.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
        SdWindowSession.computeImeLayout(toast, sheetBase, H, TOP, KB, frame, content, visible);
        require(frame.equals(sheetBase) && content.bottom == 0 && visible.bottom == 0,
                "Non-focusable window should not move: " + frame);

        System.out.println("IME_INSETS_PAN=PASS|resize=true|unspecified=true|pan=true|bottom_sheet_shift=true|restore=true");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)

    with tempfile.TemporaryDirectory(prefix='saildroid-ime-pan-') as tmp:
        work = Path(tmp)
        stubs = work / 'stubs'
        (stubs / 'android/os').mkdir(parents=True)
        (stubs / 'android/os/Binder.java').write_text(fixture.BINDER, encoding='utf-8')
        probe = work / 'ImeInsetsPanProbe.java'
        probe.write_text(PROBE, encoding='utf-8')
        out = work / 'out'
        out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-classpath', cp, '-d', str(out),
            str(stubs / 'android/os/Binder.java'), str(probe),
        ], check=True)
        subprocess.run([
            'java', '-classpath', str(out) + os.pathsep + cp, 'ImeInsetsPanProbe',
        ], check=True, timeout=20)


if __name__ == '__main__':
    main()
