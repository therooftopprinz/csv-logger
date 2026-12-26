package csvlogger;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * Receiver and file writer for csv-logger datagrams (the Java side of the C++ library's wire).
 *
 * <p>A datagram is {@code <device>.<name>.<boot> <M> <csv line>}, M = H (header of an every_row
 * stream), C (header of an on_change stream), D (data row) or S (snapshot of an on_change stream).
 * Each stream (device, name, boot) is written to {@code <dir>/<device>_<name>.<boot>.log.<NNN>}:
 * the first unused NNN when a file is opened, the next one after a rotation (it widens past 999),
 * every file starting with the header and, for an on_change stream, the last row again, so each
 * file stands alone. This is the same file format as the C++ {@code file_helper}; the golden files
 * in tests/golden are produced by the C++ side and checked against this class.
 *
 * <p>Whole lines only (one write per line), {@link #sync()} (or {@link #maintain}) calls
 * FileDescriptor.sync() on the open files. Not thread safe: call from one thread (the USB channel
 * worker), or synchronize outside.
 */
public final class CsvLogger implements AutoCloseable {
    /** How often maintain() syncs the open files. */
    public static final long SYNC_PERIOD_MS = 5000;

    /** Counters, for the phone's own logger_stat stream. */
    public static final class Stats {
        public long datagrams, rows, snapshotsSkipped, badDatagrams, rowsBeforeHeader, writeErrors, rotations,
                filesOpened, headers;
    }

    private static final class Stream {
        final String device, name, key;
        final long boot;
        String header;
        boolean onChange;
        String lastRow;
        FileOutputStream out;
        long bytes, lines, bodyLines;
        int nextNumber;
        File file;

        Stream(String device, String name, long boot) {
            this.device = device;
            this.name = name;
            this.boot = boot;
            this.key = device + "." + name + "." + boot;
        }
    }

    private final File dir;
    private final Map<String, Stream> streams = new HashMap<>();
    private final Map<String, Integer> maxLinesByName = new HashMap<>();
    private final Map<String, Long> maxBytesByName = new HashMap<>();
    private int defaultMaxLines;
    private long defaultMaxBytes;
    private long lastSyncMs = Long.MIN_VALUE / 2;
    public final Stats stats = new Stats();

    /**
     * @param dir the session directory (created when the first file is opened)
     * @param defaultMaxLines rotate after this many data rows per file (0 = no limit)
     * @param defaultMaxBytes rotate before a file would pass this many bytes (0 = no limit)
     */
    public CsvLogger(File dir, int defaultMaxLines, long defaultMaxBytes) {
        this.dir = dir;
        this.defaultMaxLines = defaultMaxLines;
        this.defaultMaxBytes = defaultMaxBytes;
    }

    /** Per-stream limits, by "device_name" (the file stem), for tests and tuning. */
    public void setLimits(String stem, int maxLines, long maxBytes) {
        maxLinesByName.put(stem, maxLines);
        maxBytesByName.put(stem, maxBytes);
    }

    /** One datagram (the bytes of one csv-log channel record). */
    public void onDatagram(byte[] data, int len) {
        onDatagram(new String(data, 0, len, StandardCharsets.UTF_8));
    }

    public void onDatagram(String datagram) {
        stats.datagrams++;
        final int s1 = datagram.indexOf(' ');
        if (s1 <= 0 || datagram.length() < s1 + 3 || datagram.charAt(s1 + 2) != ' ') {
            stats.badDatagrams++;
            return;
        }
        final char marker = datagram.charAt(s1 + 1);
        final String text = datagram.substring(s1 + 3);
        final String prefix = datagram.substring(0, s1);
        final int firstDot = prefix.indexOf('.');
        final int lastDot = prefix.lastIndexOf('.');
        if (firstDot <= 0 || lastDot <= firstDot + 1 || lastDot == prefix.length() - 1) {
            stats.badDatagrams++;
            return;
        }
        final long boot;
        try {
            boot = Long.parseLong(prefix.substring(lastDot + 1));
        } catch (NumberFormatException e) {
            stats.badDatagrams++;
            return;
        }
        final String device = prefix.substring(0, firstDot);
        final String name = prefix.substring(firstDot + 1, lastDot);
        Stream st = streams.get(prefix);
        if (st == null) {
            closeOlderBoots(device, name, boot);
            st = new Stream(device, name, boot);
            streams.put(prefix, st);
        }
        switch (marker) {
            case 'H':
            case 'C':
                st.header = text;
                st.onChange = marker == 'C';
                stats.headers++;
                break;
            case 'D':
                writeRow(st, text, false);
                break;
            case 'S':
                writeRow(st, text, true);
                break;
            default:
                stats.badDatagrams++;
        }
    }

    /** A row of the phone's own streams (device "phone"): the same path and files as the boards'. */
    public void localRow(String name, long boot, String header, boolean onChange, String row) {
        final String prefix = "phone." + name + "." + boot;
        if (!streams.containsKey(prefix) || streams.get(prefix).header == null) {
            onDatagram(prefix + " " + (onChange ? 'C' : 'H') + " " + header);
        }
        onDatagram(prefix + " D " + row);
    }

    private void writeRow(Stream st, String row, boolean snapshot) {
        if (st.header == null) {
            stats.rowsBeforeHeader++;
            return;
        }
        if (snapshot && row.equals(st.lastRow)) {
            stats.snapshotsSkipped++;
            return;
        }
        boolean rotated = false;
        if (st.out != null && st.lines > 0) {
            final int maxLines = limitLines(st);
            final long maxBytes = limitBytes(st);
            if ((maxBytes > 0 && st.bytes + row.getBytes(StandardCharsets.UTF_8).length + 1 > maxBytes)
                    || (maxLines > 0 && st.bodyLines >= maxLines)) {
                closeFile(st);
                rotated = true;
            }
        }
        if (st.out == null) {
            if (!openFile(st, rotated || st.nextNumber > 0)) {
                return;
            }
            if (!writeLine(st, st.header, false)) {
                return;
            }
            if (st.onChange && st.lastRow != null && !row.equals(st.lastRow)) {
                // The last row again, so the file stands alone (not counted against the limit).
                writeLine(st, st.lastRow, false);
            }
        }
        if (writeLine(st, row, true)) {
            stats.rows++;
        }
        st.lastRow = row;
    }

    private int limitLines(Stream st) {
        final Integer v = maxLinesByName.get(st.device + "_" + st.name);
        return v != null ? v : defaultMaxLines;
    }

    private long limitBytes(Stream st) {
        final Long v = maxBytesByName.get(st.device + "_" + st.name);
        return v != null ? v : defaultMaxBytes;
    }

    private boolean openFile(Stream st, boolean rotation) {
        if (!dir.isDirectory() && !dir.mkdirs() && !dir.isDirectory()) {
            stats.writeErrors++;
            return false;
        }
        final String stem = st.device + "_" + st.name + "." + st.boot + ".log.";
        for (;;) {
            String number = Integer.toString(st.nextNumber);
            while (number.length() < 3) {
                number = "0" + number;
            }
            final File f = new File(dir, stem + number);
            st.nextNumber++;
            if (f.exists()) {
                continue;
            }
            try {
                st.out = new FileOutputStream(f, true);
            } catch (IOException e) {
                stats.writeErrors++;
                return false;
            }
            st.file = f;
            break;
        }
        st.bytes = 0;
        st.lines = 0;
        st.bodyLines = 0;
        stats.filesOpened++;
        if (rotation) {
            stats.rotations++;
        }
        return true;
    }

    private boolean writeLine(Stream st, String line, boolean body) {
        final byte[] bytes = (line + "\n").getBytes(StandardCharsets.UTF_8);
        try {
            st.out.write(bytes);
        } catch (IOException e) {
            // A failed write may leave a partial line: close, the next row opens a new file.
            stats.writeErrors++;
            closeFile(st);
            return false;
        }
        st.bytes += bytes.length;
        st.lines++;
        if (body) {
            st.bodyLines++;
        }
        return true;
    }

    private void closeFile(Stream st) {
        if (st.out != null) {
            try {
                st.out.close();
            } catch (IOException ignored) {
                // nothing to do
            }
            st.out = null;
        }
    }

    // A new boot of a device: the older boots of the same stream are done.
    private void closeOlderBoots(String device, String name, long boot) {
        final Iterator<Map.Entry<String, Stream>> it = streams.entrySet().iterator();
        while (it.hasNext()) {
            final Stream st = it.next().getValue();
            if (st.device.equals(device) && st.name.equals(name) && st.boot != boot) {
                closeFile(st);
                it.remove();
            }
        }
    }

    /** Syncs every open file to storage (FileDescriptor.sync()). */
    public void sync() {
        for (Stream st : streams.values()) {
            if (st.out != null) {
                try {
                    st.out.getFD().sync();
                } catch (IOException e) {
                    stats.writeErrors++;
                }
            }
        }
    }

    /** Call every second or so with a monotonic ms clock: syncs every SYNC_PERIOD_MS. */
    public void maintain(long nowMs) {
        if (nowMs - lastSyncMs >= SYNC_PERIOD_MS) {
            lastSyncMs = nowMs;
            sync();
        }
    }

    /**
     * Retention: deletes the oldest files under {@code root} (by modification time) until the
     * total is at most {@code maxBytes}. Files being written are kept.
     */
    public int trim(File root, long maxBytes) {
        final List<File> files = new ArrayList<>();
        collect(root, files);
        long total = 0;
        for (File f : files) {
            total += f.length();
        }
        files.sort((a, b) -> Long.compare(a.lastModified(), b.lastModified()));
        int deleted = 0;
        for (File f : files) {
            if (total <= maxBytes) {
                break;
            }
            if (isOpen(f)) {
                continue;
            }
            final long len = f.length();
            if (f.delete()) {
                total -= len;
                deleted++;
            }
        }
        return deleted;
    }

    private boolean isOpen(File f) {
        for (Stream st : streams.values()) {
            if (st.out != null && f.equals(st.file)) {
                return true;
            }
        }
        return false;
    }

    private static void collect(File root, List<File> out) {
        final File[] list = root.listFiles();
        if (list == null) {
            return;
        }
        for (File f : list) {
            if (f.isDirectory()) {
                collect(f, out);
            } else if (f.getName().contains(".log.")) {
                out.add(f);
            }
        }
    }

    @Override
    public void close() {
        for (Stream st : streams.values()) {
            closeFile(st);
        }
        streams.clear();
    }
}
