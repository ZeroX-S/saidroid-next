#!/usr/bin/env python3
"""Verify M2 cross-app Intent registry matching, Intent JSON round-trip, and Sailfish Share resolution."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

STUBS = {
    'SdApkPackage.java': '''
import android.content.pm.ApplicationInfo;
public class SdApkPackage {
    public static final String NAME = "com.example.caller";
    public static String processName() { return NAME; }
    public static ApplicationInfo applicationInfo() {
        ApplicationInfo info = new ApplicationInfo();
        info.packageName = NAME;
        return info;
    }
}
''',
    'SdPermissionController.java': '''
public class SdPermissionController {
    public static final String PACKAGE = "org.saildroid.permissioncontroller";
}
''',
    'SdActivityHost.java': '''
import android.content.Intent;
import android.os.IBinder;
public class SdActivityHost {
    public static String lastToken;
    public static String lastCaller;
    public static Intent lastIntent;
    public static int immediateCalls;
    public static void deliverExternalResult(IBinder t, String w, int r, int c, Intent d) {}
    public static void launchCrossAppIntent(Intent i, String caller, String tok) {
        lastIntent = i; lastCaller = caller; lastToken = tok;
    }
    public static boolean launchCrossAppIntentNow(Intent i, String caller, String tok) {
        immediateCalls++; lastIntent = i; lastCaller = caller; lastToken = tok;
        return true;
    }
}
''',
    'SdRuntimeDiagnostics.java': '''
public class SdRuntimeDiagnostics {
    public static void write(String msg) {}
}
''',
    'org/saildroid/host/HostApi.java': '''
package org.saildroid.host;
public class HostApi {
    public static String mockPayload = "";
    public static void openExternalUrl(String u) {}
    public static void openHostSettings(String p) {}
    public static boolean openInstaller(String p) { return true; }
    public static String startCrossAppIntent(String c, String t, String cls, String j, String tok) { return tok; }
    public static String fetchCrossAppPayload(String tok) { return mockPayload; }
    public static boolean deliverCrossAppResult(String tok, int code, String j) { return true; }
    public static boolean shareToHost(String title, String mime, String text, String files) { return true; }
}
''',
}

PROBE = r'''
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import java.io.File;
import java.io.FileOutputStream;
import java.util.List;

public class CrossAppIntentProbe {
    static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Throwable {
        File reg = new File(System.getProperty("saildroid.intent.registry"));
        reg.getParentFile().mkdirs();
        String fixture = "{"
            + "\"schema\":\"saildroid-intent-registry-v1\","
            + "\"packages\":{"
            + "  \"com.example.viewer\":{"
            + "    \"label\":\"Image Viewer\","
            + "    \"apk\":\"/tmp/viewer.apk\","
            + "    \"activities\":["
            + "      {\"name\":\"com.example.viewer.ViewActivity\",\"label\":\"Viewer\",\"exported\":true,\"filters\":["
            + "        {\"actions\":[\"android.intent.action.VIEW\"],\"categories\":[\"android.intent.category.DEFAULT\"],\"schemes\":[\"file\",\"content\"],\"hosts\":[],\"mimeTypes\":[\"image/*\"],\"priority\":10},"
            + "        {\"actions\":[\"android.intent.action.VIEW\"],\"categories\":[\"android.intent.category.DEFAULT\",\"android.intent.category.BROWSABLE\"],\"schemes\":[\"myviewer\"],\"hosts\":[\"open\"],\"mimeTypes\":[],\"priority\":5}"
            + "      ]},"
            + "      {\"name\":\"com.example.viewer.InternalActivity\",\"label\":\"Secret\",\"exported\":false,\"filters\":["
            + "        {\"actions\":[\"android.intent.action.VIEW\"],\"categories\":[\"android.intent.category.DEFAULT\"],\"schemes\":[\"secret\"],\"hosts\":[],\"mimeTypes\":[],\"priority\":0}"
            + "      ]}"
            + "    ]"
            + "  },"
            + "  \"com.example.caller\":{"
            + "    \"label\":\"Self App\","
            + "    \"apk\":\"/tmp/self.apk\","
            + "    \"activities\":["
            + "      {\"name\":\"com.example.caller.Main\",\"label\":\"Self\",\"exported\":true,\"filters\":["
            + "        {\"actions\":[\"android.intent.action.VIEW\"],\"categories\":[\"android.intent.category.DEFAULT\"],\"schemes\":[\"myviewer\"],\"hosts\":[\"open\"],\"mimeTypes\":[],\"priority\":99}"
            + "      ]}"
            + "    ]"
            + "  }"
            + "}}";
        try (FileOutputStream out = new FileOutputStream(reg)) {
            out.write(fixture.getBytes("UTF-8"));
        }
        SdIntentRegistry.resetCacheForTesting();

        // 1. Implicit MIME wildcard match (image/png -> image/*), excluding selfPackage.
        Intent viewImg = new Intent(Intent.ACTION_VIEW);
        viewImg.setDataAndType(Uri.parse("file:///tmp/photo.png"), "image/png");
        List<ResolveInfo> res1 = SdIntentRegistry.query(viewImg, "image/png", "com.example.caller", PackageManager.MATCH_DEFAULT_ONLY);
        require(res1.size() == 1, "Expected 1 viewer match, got " + res1.size());
        require("com.example.viewer".equals(res1.get(0).activityInfo.packageName), "Wrong package");
        require("com.example.viewer.ViewActivity".equals(res1.get(0).activityInfo.name), "Wrong activity");

        // 2. Custom deep-link scheme + host match.
        Intent deep = new Intent(Intent.ACTION_VIEW, Uri.parse("myviewer://open/doc/7"));
        List<ResolveInfo> res2 = SdIntentRegistry.query(deep, null, "com.example.caller", 0);
        require(res2.size() == 1 && "com.example.viewer".equals(res2.get(0).activityInfo.packageName),
                "Deep link match failed");

        // 3. Non-exported activity must NEVER match (neither implicit nor explicit).
        Intent secretImplicit = new Intent(Intent.ACTION_VIEW, Uri.parse("secret://private"));
        require(SdIntentRegistry.query(secretImplicit, null, "com.example.caller", 0).isEmpty(),
                "Non-exported activity matched implicitly");
        Intent secretExplicit = new Intent().setComponent(new ComponentName("com.example.viewer", "com.example.viewer.InternalActivity"));
        require(SdIntentRegistry.query(secretExplicit, null, "com.example.caller", 0).isEmpty(),
                "Non-exported activity matched explicitly");

        // 4. Explicit exported ComponentName match.
        Intent exp = new Intent().setComponent(new ComponentName("com.example.viewer", "com.example.viewer.ViewActivity"));
        List<ResolveInfo> res4 = SdIntentRegistry.query(exp, null, "com.example.caller", 0);
        require(res4.size() == 1, "Explicit exported component failed");

        // 5. Intent JSON serialize/deserialize round-trip.
        Intent rich = new Intent(Intent.ACTION_SEND);
        rich.setDataAndType(Uri.parse("file:///tmp/pic.jpg"), "image/jpeg");
        rich.addCategory(Intent.CATEGORY_DEFAULT);
        rich.setComponent(new ComponentName("com.example.viewer", "com.example.viewer.ViewActivity"));
        rich.putExtra(Intent.EXTRA_TEXT, "Hello Sailfish");
        rich.putExtra("count", 42);
        rich.putExtra("flag", true);
        rich.putExtra("tags", new String[]{"a", "b"});
        String json = SdExternalIntents.serializeIntent(rich, null);
        Intent round = SdExternalIntents.deserializeIntent(json);
        require(Intent.ACTION_SEND.equals(round.getAction()), "Action round-trip failed");
        require("image/jpeg".equals(round.getType()), "Type round-trip failed");
        require("file:///tmp/pic.jpg".equals(round.getDataString()), "Data round-trip failed");
        require("Hello Sailfish".equals(round.getStringExtra(Intent.EXTRA_TEXT)), "String extra failed");
        require(round.getIntExtra("count", 0) == 42, "Int extra failed");
        require(round.getBooleanExtra("flag", false), "Bool extra failed");
        String[] tags = round.getStringArrayExtra("tags");
        require(tags != null && tags.length == 2 && "b".equals(tags[1]), "String[] extra failed");

        // 5b. Binary/primitive-array/nested-Bundle extras (e.g. OAuth checksums) and expectResult flag.
        byte[] checksum = new byte[]{0x01, (byte) 0xab, 0x00, (byte) 0xff, 0x42};
        rich.putExtra("checksum", checksum);
        rich.putExtra("empty_bytes", new byte[0]);
        rich.putExtra("b_val", (byte) -7);
        rich.putExtra("s_val", (short) 32000);
        rich.putExtra("c_val", 'Z');
        rich.putExtra("nums", new int[]{3, 1, 4});
        rich.putExtra("longs", new long[]{10000000000L, -2L});
        android.os.Bundle nested = new android.os.Bundle();
        nested.putString("k", "v");
        nested.putByteArray("nb", new byte[]{9, 8});
        rich.putExtra("nested", nested);
        java.util.ArrayList<String> sl = new java.util.ArrayList<String>();
        sl.add("x"); sl.add("y");
        rich.putStringArrayListExtra("sl", sl);
        String jsonRes = SdExternalIntents.serializeIntent(rich, null, true);
        require(jsonRes.contains("\"expectResult\":true"), "expectResult missing");
        Intent round2 = SdExternalIntents.deserializeIntent(jsonRes);
        require(java.util.Arrays.equals(checksum, round2.getByteArrayExtra("checksum")), "byte[] extra failed");
        require(java.util.Arrays.equals(new byte[0], round2.getByteArrayExtra("empty_bytes")), "empty byte[] failed");
        require(round2.getByteExtra("b_val", (byte) 0) == (byte) -7, "byte extra failed");
        require(round2.getShortExtra("s_val", (short) 0) == (short) 32000, "short extra failed");
        require(round2.getCharExtra("c_val", 'A') == 'Z', "char extra failed");
        require(java.util.Arrays.equals(new int[]{3, 1, 4}, round2.getIntArrayExtra("nums")), "int[] extra failed");
        require(java.util.Arrays.equals(new long[]{10000000000L, -2L}, round2.getLongArrayExtra("longs")), "long[] extra failed");
        android.os.Bundle rn = round2.getBundleExtra("nested");
        require(rn != null && "v".equals(rn.getString("k")) && java.util.Arrays.equals(new byte[]{9, 8}, rn.getByteArray("nb")), "nested Bundle failed");
        java.util.ArrayList<String> rsl = round2.getStringArrayListExtra("sl");
        require(rsl != null && rsl.size() == 2 && "y".equals(rsl.get(1)), "ArrayList<String> failed");

        // 5c. Cold-start buffering suppresses concurrent main launch and honors expectResult=false.
        Intent oauth = new Intent().setComponent(new ComponentName("com.example.caller", "com.example.caller.Auth"));
        oauth.putExtra("checksum", checksum);
        org.json.JSONObject wrapNoRes = new org.json.JSONObject();
        wrapNoRes.put("token", "tok-nores");
        wrapNoRes.put("callerPackage", "com.example.peer");
        wrapNoRes.put("targetPackage", "com.example.caller");
        wrapNoRes.put("targetClass", "com.example.caller.Auth");
        wrapNoRes.put("intent", SdExternalIntents.serializeIntent(oauth, null, false));
        org.saildroid.host.HostApi.mockPayload = wrapNoRes.toString();
        require(SdExternalIntents.tryBufferEarlyCrossAppIntent("tok-nores"), "Expected early buffer before initial launch");
        require(SdExternalIntents.consumeEarlyCrossAppIntents(), "Expected early consume to report launched");
        require(SdActivityHost.immediateCalls == 1, "Expected 1 immediate launch");
        require("com.example.peer".equals(SdActivityHost.lastCaller), "Caller mismatch");
        require(SdActivityHost.lastToken == null, "Fire-and-forget intent must not pass result token");
        require(java.util.Arrays.equals(checksum, SdActivityHost.lastIntent.getByteArrayExtra("checksum")), "Early intent lost byte[]");
        require(!SdExternalIntents.tryBufferEarlyCrossAppIntent("tok-after"), "Must not buffer after initial launch");

        // 6. Sailfish native share resolution for ACTION_SEND / ACTION_CHOOSER.
        Intent share = new Intent(Intent.ACTION_SEND);
        share.setType("text/plain");
        share.putExtra(Intent.EXTRA_TEXT, "Share me");
        Intent chooser = Intent.createChooser(share, "Share");
        ResolveInfo shareRes = SdExternalIntents.resolve(chooser, "text/plain");
        require(shareRes != null && SdExternalIntents.SHARE_CLASS.equals(shareRes.activityInfo.name),
                "Sailfish share fallback failed");

        System.out.println("CROSS_APP_INTENT=PASS|mime_match=ok|deeplink=ok|exported_guard=ok|json_roundtrip=ok|sfos_share=ok");
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    arguments = parser.parse_args()
    repo = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='saildroid-cross-intent-') as tmp:
        root = Path(tmp)
        sources = []
        for rel, code in STUBS.items():
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(code, encoding='utf-8', newline='\n')
            sources.append(p)
        for real in ('SdGmsPolicy.java', 'SdIntentRegistry.java', 'SdExternalIntents.java'):
            p = root / real
            p.write_bytes((repo / 'scripts/device' / real).read_bytes())
            sources.append(p)
        probe = root / 'CrossAppIntentProbe.java'
        probe.write_text(PROBE, encoding='utf-8', newline='\n')
        sources.append(probe)
        classes = root / 'classes'
        classes.mkdir()
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-cp', str(arguments.framework), '-d', str(classes), *map(str, sources),
        ], check=True)
        subprocess.run([
            'java',
            '-Dsaildroid.intent.registry=' + str(root / 'shared-registry/intents.json'),
            '-cp', os.pathsep.join([str(classes), str(arguments.framework)]),
            'CrossAppIntentProbe',
        ], check=True)


if __name__ == '__main__':
    main()
