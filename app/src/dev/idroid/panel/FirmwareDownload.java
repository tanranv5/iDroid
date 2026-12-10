// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.CRC32;
import java.util.zip.DataFormatException;
import java.util.zip.Inflater;

/**
 * The firmware, from Apple's servers: of the IPSW (a zip archive, 11.4 GB) only the members
 * iDroid uses, read with byte ranges: the System volume's image, the OS cryptex's (the
 * shared cache) and the phone's device tree. Each goes to files/firmware/NAME.part, from
 * where it stopped, until it is whole; then its CRC (the zip's) is checked and it is
 * renamed NAME. Run by DownloadService; the guide shows `status`.
 */
final class FirmwareDownload {
    private static final String TAG = "iDroid";

    /** The firmware iDroid runs (README): one build, for one phone. */
    static final String VERSION = "27.2.1", BUILD = "24B156", DEVICE = "iPhone14,7", DEVICE_NAME = "iPhone 14";
    static final String URL_IPSW = "https://updates.cdn-apple.com/2026FallFCS/c88fcdd7-5c0b-4f57-81f3-42fc081327fc/"
            + "iPhone14,7_27.2.1_24B156_Restore.ipsw";
    private static final long IPSW_SIZE = 11435790353L;
    /**
     * The members, with their sizes in the archive (a check, and the total before the archive is read).
     * fwprep's install.go has them too, and the IPSW's size, for an IPSW on the phone.
     */
    static final String SYSTEM = "141-10327-223.dmg.aea", CRYPTEX = "141-09773-235.dmg.aea",
            DEVICE_TREE = "Firmware/all_flash/DeviceTree.d27ap.im4p";
    private static final String[] MEMBERS = {DEVICE_TREE, CRYPTEX, SYSTEM};
    private static final long[] SIZES = {51588L, 2415919104L, 8388608000L};
    static final long TOTAL = SIZES[0] + SIZES[1] + SIZES[2];

    enum Phase { IDLE, CONNECTING, DOWNLOADING, WAITING, VERIFYING, PAUSED, DONE, FAILED }

    /** What the guide and the notification show; written by the download's thread. */
    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile long done;
        volatile double speed;     // bytes a second, smoothed
        volatile int retryIn;      // seconds, while WAITING
        volatile String error;     // while FAILED
        volatile boolean noSpace;  // while FAILED
    }

    static final Status status = new Status();

    private final Context context;
    private volatile boolean stopped;
    private volatile HttpURLConnection current;
    private String etag;

    FirmwareDownload(Context c) {
        context = c.getApplicationContext();
    }

    static File dir(Context c) {
        return new File(Kernel.home(c), "firmware");
    }

    /** Where a member goes, whole and checked. */
    static File file(Context c, String member) {
        return new File(dir(c), member.substring(member.lastIndexOf('/') + 1));
    }

    private static File part(Context c, String member) {
        return new File(file(c, member).getPath() + ".part");
    }

    static boolean downloaded(Context c) {
        for (String m : MEMBERS) if (!file(c, m).exists()) return false;
        return true;
    }

    /** How much is on the device: what the guide shows before a download starts again. */
    static long have(Context c) {
        long n = 0;
        for (String m : MEMBERS) n += file(c, m).exists() ? sizeOf(m) : part(c, m).length();
        return n;
    }

    static void delete(Context c) {
        for (String m : MEMBERS) {
            file(c, m).delete();
            part(c, m).delete();
        }
        status.phase = Phase.IDLE;
        status.done = 0;
    }

    private static long sizeOf(String member) {
        for (int i = 0; i < MEMBERS.length; i++) if (MEMBERS[i].equals(member)) return SIZES[i];
        throw new IllegalArgumentException(member);
    }

    /** Ends the download where it is (from any thread); run() returns with PAUSED. */
    void stop() {
        stopped = true;
        HttpURLConnection c = current;
        if (c != null) c.disconnect();
    }

    private static final class Stopped extends IOException { }

    /** A download that trying again would not mend. */
    private static final class Failed extends IOException {
        final boolean noSpace;

        Failed(String why, boolean noSpace) {
            super(why);
            this.noSpace = noSpace;
        }
    }

    /** Downloads what is missing; returns when it is all there, paused, or failed for good. */
    void run() {
        status.error = null;
        status.noSpace = false;
        status.speed = 0;
        status.done = have(context);
        int wait = 2;
        while (true) {
            status.phase = Phase.CONNECTING;
            try {
                dir(context).mkdirs();
                List<Member> plan = plan();
                for (Member m : plan) {
                    if (file(context, m.name).exists()) continue;
                    fetch(m);
                    wait = 2;
                }
                status.phase = Phase.DONE;
                return;
            } catch (Stopped e) {
                status.phase = Phase.PAUSED;
                return;
            } catch (Failed e) {
                Log.e(TAG, "firmware download failed", e);
                status.error = e.getMessage();
                status.noSpace = e.noSpace;
                status.phase = Phase.FAILED;
                return;
            } catch (IOException e) {
                if (stopped) {
                    status.phase = Phase.PAUSED;
                    return;
                }
                if (isNoSpace(e)) {
                    status.error = e.getMessage();
                    status.noSpace = true;
                    status.phase = Phase.FAILED;
                    return;
                }
                // The network, most likely: again, after a while that grows to half a minute.
                Log.w(TAG, "firmware download: " + e + "; again in " + wait + " s");
                status.speed = 0;
                status.phase = Phase.WAITING;
                for (int s = wait; s > 0 && !stopped; s--) {
                    status.retryIn = s;
                    try {
                        Thread.sleep(1000);
                    } catch (InterruptedException x) {
                        stop();
                    }
                }
                if (stopped) {
                    status.phase = Phase.PAUSED;
                    return;
                }
                wait = Math.min(wait * 2, 30);
            }
        }
    }

    private static boolean isNoSpace(IOException e) {
        String m = String.valueOf(e.getMessage());
        return m.contains("ENOSPC") || m.contains("No space left");
    }

    // ---- the archive ----

    private static final class Member {
        String name;
        int method;       // 0 stored, 8 deflated
        long crc, size, compressedSize, header;  // header: the local header's offset
        long data;        // the data's offset, from the local header
    }

    /** The members to fetch, where they are in the archive, from its end (the central directory). */
    private List<Member> plan() throws IOException {
        etag = null;
        byte[] tail = get(-1, 65536);  // also takes the archive's ETag, which later ranges are bound to
        ByteBuffer b = ByteBuffer.wrap(tail).order(ByteOrder.LITTLE_ENDIAN);
        int eocd = -1;
        for (int i = tail.length - 22; i >= 0; i--)
            if (b.getInt(i) == 0x06054b50) {
                eocd = i;
                break;
            }
        if (eocd < 0) throw new Failed("not a zip archive", false);
        long cdSize = b.getInt(eocd + 12) & 0xffffffffL, cdOffset = b.getInt(eocd + 16) & 0xffffffffL;
        if (cdOffset == 0xffffffffL || cdSize == 0xffffffffL) {
            // ZIP64: its locator just before the end record gives its own end record.
            int loc = eocd - 20;
            if (loc < 0 || b.getInt(loc) != 0x07064b50) throw new Failed("no ZIP64 end record", false);
            long z = b.getLong(loc + 8);
            byte[] rec = get(z, 56);
            ByteBuffer r = ByteBuffer.wrap(rec).order(ByteOrder.LITTLE_ENDIAN);
            if (r.getInt(0) != 0x06064b50) throw new Failed("bad ZIP64 end record", false);
            cdSize = r.getLong(40);
            cdOffset = r.getLong(48);
        }
        if (cdSize > (16 << 20)) throw new Failed("central directory of " + cdSize + " bytes", false);
        ByteBuffer cd = ByteBuffer.wrap(get(cdOffset, (int) cdSize)).order(ByteOrder.LITTLE_ENDIAN);
        List<Member> plan = new ArrayList<>();
        for (int p = 0; p + 46 <= cd.limit() && cd.getInt(p) == 0x02014b50; ) {
            Member m = new Member();
            m.method = cd.getShort(p + 10) & 0xffff;
            m.crc = cd.getInt(p + 16) & 0xffffffffL;
            m.compressedSize = cd.getInt(p + 20) & 0xffffffffL;
            m.size = cd.getInt(p + 24) & 0xffffffffL;
            int nameLen = cd.getShort(p + 28) & 0xffff, extraLen = cd.getShort(p + 30) & 0xffff,
                    commentLen = cd.getShort(p + 32) & 0xffff;
            m.header = cd.getInt(p + 42) & 0xffffffffL;
            m.name = new String(cd.array(), p + 46, nameLen, StandardCharsets.UTF_8);
            // The ZIP64 extra field holds, in this order, those of the three that did not fit.
            for (int e = p + 46 + nameLen; e + 4 <= p + 46 + nameLen + extraLen; ) {
                int id = cd.getShort(e) & 0xffff, len = cd.getShort(e + 2) & 0xffff;
                if (id == 1) {
                    int f = e + 4;
                    if (m.size == 0xffffffffL) { m.size = cd.getLong(f); f += 8; }
                    if (m.compressedSize == 0xffffffffL) { m.compressedSize = cd.getLong(f); f += 8; }
                    if (m.header == 0xffffffffL) m.header = cd.getLong(f);
                }
                e += 4 + len;
            }
            for (int i = 0; i < MEMBERS.length; i++)
                if (MEMBERS[i].equals(m.name)) {
                    if (m.compressedSize != SIZES[i] || (m.method != 0 && m.method != 8))
                        throw new Failed(m.name + " is not as expected", false);
                    plan.add(m);
                }
            p += 46 + nameLen + extraLen + commentLen;
        }
        if (plan.size() != MEMBERS.length) throw new Failed("the archive lacks members iDroid needs", false);
        // The smallest first: what goes wrong with the archive shows in seconds, not after gigabytes.
        java.util.Collections.sort(plan, (x, y) -> Long.compare(x.compressedSize, y.compressedSize));
        for (Member m : plan) {
            ByteBuffer h = ByteBuffer.wrap(get(m.header, 30)).order(ByteOrder.LITTLE_ENDIAN);
            if (h.getInt(0) != 0x04034b50) throw new Failed("bad local header of " + m.name, false);
            m.data = m.header + 30 + (h.getShort(26) & 0xffff) + (h.getShort(28) & 0xffff);
        }
        return plan;
    }

    // ---- the members ----

    private void fetch(Member m) throws IOException {
        File part = part(context, m.name), whole = file(context, m.name);
        long have = part.length();
        if (have > m.compressedSize) {  // not this member's
            part.delete();
            have = 0;
        }
        long free = Setup.freeStorage(context);
        if (!new File(Kernel.home(context), "setup-ignore-space").exists() && free < m.compressedSize - have + (256L << 20))
            throw new Failed("not enough free storage", true);
        if (have < m.compressedSize) {
            HttpURLConnection c = open(m.data + have, m.data + m.compressedSize - 1);
            status.phase = Phase.DOWNLOADING;
            byte[] buf = new byte[1 << 20];
            long sampleAt = System.nanoTime(), sampleDone = status.done;
            try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(part, true)) {
                for (int n; have < m.compressedSize && (n = in.read(buf, 0, (int) Math.min(buf.length, m.compressedSize - have))) > 0; ) {
                    if (stopped) throw new Stopped();
                    out.write(buf, 0, n);
                    have += n;
                    status.done += n;
                    long now = System.nanoTime();
                    if (now - sampleAt >= 1_000_000_000L) {
                        double rate = (status.done - sampleDone) * 1e9 / (now - sampleAt);
                        status.speed = status.speed == 0 ? rate : 0.8 * status.speed + 0.2 * rate;
                        sampleAt = now;
                        sampleDone = status.done;
                    }
                }
            } finally {
                current = null;
                c.disconnect();
            }
            if (stopped) throw new Stopped();
            if (have < m.compressedSize) throw new IOException("the connection ended early");
        }
        status.phase = Phase.VERIFYING;
        if (m.method == 8) {
            byte[] data = inflate(readAll(part), m.size);
            if (crc(data) != m.crc) {
                part.delete();
                throw new Failed(m.name + ": wrong checksum", false);
            }
            try (OutputStream out = new FileOutputStream(part)) {
                out.write(data);
            }
        } else if (crc(part) != m.crc) {
            status.done -= part.length();
            part.delete();
            throw new IOException(m.name + ": wrong checksum, downloading it again");
        }
        if (!part.renameTo(whole)) throw new Failed("cannot rename " + part, false);
        Log.i(TAG, "firmware: " + m.name + " downloaded");
    }

    private long crc(File f) throws IOException {
        CRC32 crc = new CRC32();
        byte[] buf = new byte[4 << 20];
        try (InputStream in = new FileInputStream(f)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                crc.update(buf, 0, n);
            }
        }
        return crc.getValue();
    }

    private static long crc(byte[] data) {
        CRC32 crc = new CRC32();
        crc.update(data);
        return crc.getValue();
    }

    private static byte[] inflate(byte[] raw, long size) throws IOException {
        if (size > (64 << 20)) throw new Failed("deflated member of " + size + " bytes", false);
        Inflater inf = new Inflater(true);
        try {
            inf.setInput(raw);
            byte[] out = new byte[(int) size];
            int n = 0;
            while (n < out.length && !inf.finished()) {
                int k = inf.inflate(out, n, out.length - n);
                if (k == 0 && (inf.needsInput() || inf.needsDictionary())) break;
                n += k;
            }
            if (n != out.length) throw new Failed("short deflated member", false);
            return out;
        } catch (DataFormatException e) {
            throw new Failed("bad deflated member", false);
        } finally {
            inf.end();
        }
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    // ---- HTTP ----

    /** Bytes `from`.. of the archive (from < 0: its last `count`). */
    private byte[] get(long from, int count) throws IOException {
        HttpURLConnection c = from < 0 ? open(-count, -1) : open(from, from + count - 1);
        try (InputStream in = c.getInputStream()) {
            return readAll(in);
        } finally {
            current = null;
            c.disconnect();
        }
    }

    /** A range of the archive, `from` to `to` inclusive; from < 0: the last -from bytes. */
    private HttpURLConnection open(long from, long to) throws IOException {
        if (stopped) throw new Stopped();
        HttpURLConnection c = (HttpURLConnection) new URL(URL_IPSW).openConnection();
        current = c;
        c.setConnectTimeout(20000);
        c.setReadTimeout(30000);
        c.setRequestProperty("Accept-Encoding", "identity");
        c.setRequestProperty("Range", from < 0 ? "bytes=" + from : "bytes=" + from + "-" + to);
        if (etag != null) c.setRequestProperty("If-Range", etag);
        int code = c.getResponseCode();
        if (code != 206) {
            c.disconnect();
            current = null;
            if (code == 200) throw new Failed("the firmware on Apple's server has changed", false);
            if (code == 404 || code == 410) throw new Failed("the firmware is no longer on Apple's server (" + code + ")", false);
            throw new IOException("HTTP " + code);
        }
        // Content-Range: bytes A-B/TOTAL: the archive this build knows.
        String range = c.getHeaderField("Content-Range");
        if (range != null && range.contains("/")) {
            String total = range.substring(range.indexOf('/') + 1).trim();
            if (!total.equals("*") && Long.parseLong(total) != IPSW_SIZE)
                throw new Failed("the firmware on Apple's server is not the expected one", false);
        }
        if (etag == null) etag = c.getHeaderField("ETag");
        return c;
    }
}
