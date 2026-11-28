#!/usr/bin/env python3
"""Verify BaseDexClassLoader provides the 3-arg in-memory DEX constructor expected by InMemoryDexClassLoader."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, default=None)
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[3]
    framework = args.framework or (repo / 'build/inputs/android-all-9-robolectric-4913185-2.jar')
    bdcl_src = repo / 'scripts/runtime/core/BaseDexClassLoader.java'
    inmem_src = repo / 'scripts/runtime/core/inmemory-loader-compat/dalvik/system/InMemoryDexClassLoader.java'
    assert bdcl_src.is_file(), bdcl_src
    assert inmem_src.is_file(), inmem_src
    assert framework.is_file(), framework

    with tempfile.TemporaryDirectory(prefix='saildroid-basedex-ctor-') as temp_dir:
        tmp = Path(temp_dir)
        stubs = tmp / 'stubs'
        classes = tmp / 'classes'
        (stubs / 'dalvik/system').mkdir(parents=True)
        (stubs / 'sun/misc').mkdir(parents=True)
        classes.mkdir()

        (stubs / 'dalvik/system/DexPathList.java').write_text(
            'package dalvik.system;\n'
            'import java.io.File;\n'
            'import java.net.URL;\n'
            'import java.nio.ByteBuffer;\n'
            'import java.util.*;\n'
            'final class DexPathList {\n'
            '    static String lastSearchPath;\n'
            '    DexPathList(ClassLoader definingContext, ByteBuffer[] dexFiles) { this(definingContext, dexFiles, null); }\n'
            '    DexPathList(ClassLoader definingContext, ByteBuffer[] dexFiles, String librarySearchPath) { lastSearchPath = librarySearchPath; }\n'
            '    DexPathList(ClassLoader definingContext, String dexPath, String librarySearchPath, File optimizedDirectory) {}\n'
            '    void addNativePath(Collection<String> libPaths) {}\n'
            '    void markTrusted() {}\n'
            '    List<String> getDexPaths() { return Collections.emptyList(); }\n'
            '    Class<?> findClass(String name, List<Throwable> suppressed) { return null; }\n'
            '    void addDexPath(String dexPath, File optimizedDirectory) {}\n'
            '    void addDexPath(String dexPath, File optimizedDirectory, boolean isTrusted) {}\n'
            '    URL findResource(String name) { return null; }\n'
            '    Enumeration<URL> findResources(String name) { return Collections.emptyEnumeration(); }\n'
            '    String findLibrary(String libraryName) { return null; }\n'
            '    List<File> getNativeLibraryDirectories() { return Collections.emptyList(); }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs / 'sun/misc/CompoundEnumeration.java').write_text(
            'package sun.misc;\n'
            'import java.util.Enumeration;\n'
            'public class CompoundEnumeration<E> implements Enumeration<E> {\n'
            '    public CompoundEnumeration(Enumeration<E>[] enums) {}\n'
            '    public boolean hasMoreElements() { return false; }\n'
            '    public E nextElement() { return null; }\n'
            '}\n',
            encoding='utf-8',
        )
        (tmp / 'Probe.java').write_text(
            'package dalvik.system;\n'
            'import java.nio.ByteBuffer;\n'
            'import java.util.*;\n'
            'public class Probe {\n'
            '    public static void main(String[] args) {\n'
            '        final List<String> seen = new ArrayList<>();\n'
            '        BaseDexClassLoader.setNativeLibraryPathListener((loader, paths) -> seen.addAll(paths));\n'
            '        new InMemoryDexClassLoader(new ByteBuffer[0], "/tmp/sd-a:/tmp/sd-b", Probe.class.getClassLoader());\n'
            '        if (!"/tmp/sd-a:/tmp/sd-b".equals(DexPathList.lastSearchPath)) throw new AssertionError(DexPathList.lastSearchPath);\n'
            '        if (!seen.equals(Arrays.asList("/tmp/sd-a", "/tmp/sd-b"))) throw new AssertionError(seen);\n'
            '        new InMemoryDexClassLoader(new ByteBuffer[0], Probe.class.getClassLoader());\n'
            '        if (DexPathList.lastSearchPath != null) throw new AssertionError(DexPathList.lastSearchPath);\n'
            '        BaseDexClassLoader.setNativeLibraryPathListener(null);\n'
            '        System.out.println("BASEDEX_INMEMORY_CTOR=PASS");\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )

        subprocess.run([
            'javac', '-encoding', 'UTF-8', '-source', '8', '-target', '8', '-nowarn',
            '-classpath', str(framework), '-d', str(stubs),
            str(stubs / 'dalvik/system/DexPathList.java'),
            str(stubs / 'sun/misc/CompoundEnumeration.java'),
        ], check=True)
        subprocess.run([
            'javac', '-encoding', 'UTF-8', '-source', '8', '-target', '8', '-nowarn',
            '-classpath', str(stubs) + os.pathsep + str(framework), '-d', str(classes),
            str(bdcl_src), str(inmem_src),
        ], check=True)

        javap_out = subprocess.check_output([
            'javap', '-p', '-cp', str(classes) + os.pathsep + str(stubs),
            'dalvik.system.BaseDexClassLoader', 'dalvik.system.InMemoryDexClassLoader',
        ], text=True)
        assert 'public dalvik.system.BaseDexClassLoader(java.nio.ByteBuffer[], java.lang.ClassLoader);' in javap_out, javap_out
        assert 'public dalvik.system.BaseDexClassLoader(java.nio.ByteBuffer[], java.lang.String, java.lang.ClassLoader);' in javap_out, javap_out
        assert 'public dalvik.system.InMemoryDexClassLoader(java.nio.ByteBuffer[], java.lang.String, java.lang.ClassLoader);' in javap_out, javap_out

        subprocess.run([
            'javac', '-encoding', 'UTF-8', '-source', '8', '-target', '8', '-nowarn',
            '-classpath', str(classes) + os.pathsep + str(stubs), '-d', str(classes),
            str(tmp / 'Probe.java'),
        ], check=True)
        out = subprocess.check_output([
            'java', '-cp', str(classes) + os.pathsep + str(stubs), 'dalvik.system.Probe',
        ], text=True)
        assert 'BASEDEX_INMEMORY_CTOR=PASS' in out, out


if __name__ == '__main__':
    main()
