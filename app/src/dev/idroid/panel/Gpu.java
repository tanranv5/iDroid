// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.util.Log;
import android.view.Display;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Hardware rendering (gpu/README.md): the GPU's host, a process of this app beside iOS's.
 * The package carries it as three native libraries, the one place an app may execute a
 * file from: libgpuhost.so (gpu-host), libreims_vgpu.so (the library it holds the device
 * of) and libreims_vgpu_compile.so (the library's shader compile helper). iOS's side, the
 * Metal bundle, is among the package's assets and goes into the root at every boot, so
 * the two ends are always of one build.
 */
final class Gpu {
    private static final String TAG = "iDroid";
    /** The host's socket, in the abstract namespace: this app's processes alone may connect. */
    private static final String SOCKET = "@dev.idroid.panel.gpu";
    private static final String BUNDLE = "assets/gpu/reims-graphics.bundle/";
    /** The GPU's host, as the package carries it. */
    static final String HOST = "libgpuhost.so";
    static final String[] PROGRAMS = {HOST, "libreims_vgpu_compile.so", "libidroidrelay.so"};

    private Gpu() { }

    /**
     * Starts the host and returns ikernel's options for a boot that draws with it; none
     * where there is no host to start (a package built without it, a file `no-gpu` beside
     * the root, a GPU the library does not take): iOS then draws on the CPU.
     */
    static List<String> start(Context c, File home) {
        String libs = c.getApplicationInfo().nativeLibraryDir;
        File host = new File(libs, HOST);
        if (!host.exists() || new File(home, "no-gpu").exists()) return Collections.emptyList();
        File dir = new File(home, "gpu"), log = new File(home, "gpu-host.log");
        new File(dir, "tmp").mkdirs();
        try {
            installBundle(c, new File(home, "root/System/Library/Extensions/reims-graphics.bundle"));
            List<String> cmd = new ArrayList<>();
            cmd.add(host.getPath());
            List<String> flags = Kernel.lines(new File(home, "gpu-host.args"));
            if (flags.isEmpty()) cmd.add("-v"); else cmd.addAll(flags);
            Collections.addAll(cmd, "--display", libs + "/libidroidrelay.so", SOCKET);
            String[] loaders = hasTurnip(libs) ? new String[]{null, libs + "/libvulkan_turnip.so"} : new String[]{null};
            for (String loader : loaders) {
                log.delete();
                ProcessBuilder b = new ProcessBuilder(cmd)
                        .directory(dir)
                        .redirectErrorStream(true)
                        .redirectOutput(log);
                configureEnv(b, dir, home, loader);
                if (loader != null) Log.i(TAG, "retrying GPU host with Mesa Turnip");
                Process p = null;
                boolean started = false;
                try {
                    p = b.start();
                    for (int i = 0; i < 150 && p.isAlive(); i++) {
                        if (says(log, "listening on")) {
                            Log.i(TAG, loader != null ? "the GPU's host is up (Turnip)" : "the GPU's host is up");
                            started = true;
                            return options(c);
                        }
                        Thread.sleep(100);
                    }
                    if (says(log, "listening on")) {
                        Log.i(TAG, loader != null ? "the GPU's host is up (Turnip)" : "the GPU's host is up");
                        started = true;
                        return options(c);
                    }
                } finally {
                    if (p != null && !started && !stopAttempt(p)) {
                        Log.w(TAG, "GPU host attempt did not exit cleanly");
                    }
                }
            }
            Log.w(TAG, "the GPU's host did not start (files/gpu-host.log): drawing on the CPU");
        } catch (IOException | InterruptedException e) {
            Log.w(TAG, "no GPU's host: drawing on the CPU", e);
        }
        return Collections.emptyList();
    }

    private static void configureEnv(ProcessBuilder b, File dir, File home, String loader) {
        b.environment().put("HOME", dir.getPath());
        b.environment().put("TMPDIR", new File(dir, "tmp").getPath());
        if (loader != null) {
            b.environment().put("IDROID_VULKAN_LOADER", loader);
            // Disable Turnip UBWC on Android AImageReader swapchain buffers to avoid
            // top-band stripe corruption and flickering on Adreno 7xx (e.g. A740).
            b.environment().put("TU_DEBUG", "noubwc");
        }
        for (String kv : Kernel.lines(new File(home, "gpu-host.env"))) {
            int eq = kv.indexOf('=');
            if (eq > 0) b.environment().put(kv.substring(0, eq), kv.substring(eq + 1));
        }
    }

    private static boolean hasTurnip(String libs) {
        return new File("/dev/kgsl-3d0").canRead()
                && new File(libs, "libvulkan_turnip.so").exists()
                && new File(libs, "libvulkan_freedreno.so").exists()
                && new File(libs, "libhook_impl.so").exists()
                && new File(libs, "libmain_hook.so").exists();
    }

    enum Probe { YES, NO_HOST, REFUSED }

    /**
     * Can this device's GPU draw for iOS? The host is started as a boot starts it (without
     * the display, on a socket of its own) and asked nothing: it listens once the library
     * has taken the device. A few seconds; not on the main thread.
     */
    static Probe probe(Context c) {
        String libs = c.getApplicationInfo().nativeLibraryDir;
        File host = new File(libs, HOST);
        if (!host.exists()) return Probe.NO_HOST;
        File home = Kernel.home(c), dir = new File(home, "gpu"), log = new File(home, "gpu-probe.log");
        new File(dir, "tmp").mkdirs();
        String[] loaders = hasTurnip(libs) ? new String[]{null, libs + "/libvulkan_turnip.so"} : new String[]{null};
        for (String loader : loaders) {
            log.delete();
            Process p = null;
            try {
                ProcessBuilder b = new ProcessBuilder(host.getPath(), "-v", SOCKET + "-probe")
                        .directory(dir)
                        .redirectErrorStream(true)
                        .redirectOutput(log);
                configureEnv(b, dir, home, loader);
                p = b.start();
                for (int i = 0; i < 150 && p.isAlive(); i++) {
                    if (says(log, "listening on")) return Probe.YES;
                    Thread.sleep(100);
                }
                if (says(log, "listening on")) return Probe.YES;
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return Probe.REFUSED;
            } catch (IOException e) {
                Log.w(TAG, "the GPU's host did not start", e);
            } finally {
                if (p != null && !stopAttempt(p)) return Probe.REFUSED;
            }
        }
        Log.w(TAG, "the GPU's host did not start (files/gpu-probe.log)");
        return Probe.REFUSED;
    }

    private static boolean stopAttempt(Process p) {
        p.destroy();
        try {
            if (p.waitFor(6, java.util.concurrent.TimeUnit.SECONDS)) return true;
            p.destroyForcibly();
            return p.waitFor(1, java.util.concurrent.TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            p.destroyForcibly();
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /** What scripts/boot-gpu.sh gives ikernel, and why, is said there. */
    private static List<String> options(Context c) {
        List<String> o = new ArrayList<>();
        Collections.addAll(o, "--gpu", SOCKET, "--gpu-not", "cameracaptured",
                "--guest-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
                "--guest-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
                "--guest-env", "RB_DISABLE_GPU=1",
                "--guest-env", "CA_DISABLE_COMPUTE_BLUR=1");
        // iOS draws as often as this screen refreshes at its fastest.
        float fastest = 0;
        Display d = c.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
        if (d != null) for (Display.Mode m : d.getSupportedModes()) fastest = Math.max(fastest, m.getRefreshRate());
        if (Math.round(fastest) > 60) Collections.addAll(o, "--refresh", String.valueOf(Math.round(fastest)));
        return o;
    }

    /** The bundle's files out of the package into `to`, where they differ. */
    private static void installBundle(Context c, File to) throws IOException {
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(BUNDLE)) continue;
                File f = new File(to, e.getName().substring(BUNDLE.length()));
                if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
                f.getParentFile().mkdirs();
                try (InputStream in = apk.getInputStream(e)) {
                    byte[] bytes = readAll(in);
                    if (f.exists() && f.length() == bytes.length && java.util.Arrays.equals(bytes, readAll(f))) continue;
                    // A new file, not the old one written over: a process that has it mapped keeps its own.
                    File fresh = new File(f.getPath() + ".new");
                    try (OutputStream out = new FileOutputStream(fresh)) {
                        out.write(bytes);
                    }
                    if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                }
            }
        }
    }

    private static byte[] readAll(InputStream in) throws IOException {
        java.io.ByteArrayOutputStream all = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new java.io.FileInputStream(f)) {
            return readAll(in);
        }
    }

    private static boolean says(File log, String what) {
        try (RandomAccessFile r = new RandomAccessFile(log, "r")) {
            byte[] b = new byte[(int) Math.min(r.length(), 65536)];
            r.readFully(b);
            return new String(b, java.nio.charset.StandardCharsets.ISO_8859_1).contains(what);
        } catch (IOException e) {
            return false;
        }
    }
}
