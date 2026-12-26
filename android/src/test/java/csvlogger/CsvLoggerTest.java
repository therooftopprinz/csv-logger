package csvlogger;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.TreeMap;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

public class CsvLoggerTest {
    private Path tmp;

    @Before
    public void setUp() throws IOException {
        tmp = Files.createTempDirectory("csvlogger");
    }

    @After
    public void tearDown() throws IOException {
        try (java.util.stream.Stream<Path> w = Files.walk(tmp)) {
            w.sorted(Collections.reverseOrder()).forEach(p -> p.toFile().delete());
        }
    }

    private static String read(File f) throws IOException {
        return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
    }

    private TreeMap<String, String> files() throws IOException {
        final TreeMap<String, String> out = new TreeMap<>();
        final File[] list = tmp.toFile().listFiles();
        if (list != null) {
            for (File f : list) {
                out.put(f.getName(), read(f));
            }
        }
        return out;
    }

    /** The C++ golden scenario (tests/golden): the same datagrams must give the same files. */
    @Test
    public void goldenFilesFromCppDatagrams() throws IOException {
        final File golden = new File(System.getProperty("csvlogger.golden", "../tests/golden"));
        final List<String> datagrams = Files.readAllLines(new File(golden, "datagrams.txt").toPath(), StandardCharsets.UTF_8);
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.setLimits("rov_stream_a", 3, 0);  // the limits golden_gen used
            l.setLimits("rov_stream_b", 2, 0);
            for (String d : datagrams) {
                l.onDatagram(d);
            }
        }
        final File[] expected = new File(golden, "expected").listFiles();
        assertTrue(expected != null && expected.length >= 4);
        final TreeMap<String, String> got = files();
        assertEquals(expected.length, got.size());
        for (File e : expected) {
            // The writer adds the device to the file stem: stream_a.9.log.000 -> rov_stream_a.9.log.000
            assertEquals("file " + e.getName(), read(e), got.get("rov_" + e.getName()));
        }
    }

    @Test
    public void rowsBeforeHeaderAreDropped() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.onDatagram("rov.x.1 D 10,1");
            assertEquals(1, l.stats.rowsBeforeHeader);
            l.onDatagram("rov.x.1 H boot_us,a");
            l.onDatagram("rov.x.1 D 20,2");
        }
        assertEquals("boot_us,a\n20,2\n", files().get("rov_x.1.log.000"));
    }

    @Test
    public void snapshotIsWrittenOnlyWhenItDiffers() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.onDatagram("rov.c.2 C boot_us,m");
            l.onDatagram("rov.c.2 S 5,A");      // a late phone: the file starts with the snapshot
            l.onDatagram("rov.c.2 S 5,A");      // resent: nothing new
            l.onDatagram("rov.c.2 D 6,B");
            l.onDatagram("rov.c.2 S 6,B");      // the same as the last row
            assertEquals(2, l.stats.snapshotsSkipped);
        }
        assertEquals("boot_us,m\n5,A\n6,B\n", files().get("rov_c.2.log.000"));
    }

    @Test
    public void newBootStartsNewFilesAndNumberingContinuesPerBoot() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.onDatagram("gnd.y.77 H boot_us,v");
            l.onDatagram("gnd.y.77 D 1,1");
            l.onDatagram("gnd.y.78 H boot_us,v");
            l.onDatagram("gnd.y.78 D 2,2");
        }
        final TreeMap<String, String> f = files();
        assertEquals("boot_us,v\n1,1\n", f.get("gnd_y.77.log.000"));
        assertEquals("boot_us,v\n2,2\n", f.get("gnd_y.78.log.000"));
    }

    @Test
    public void existingFilesAreNeverAppendedTo() throws IOException {
        for (int session = 0; session < 2; session++) {
            try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
                l.onDatagram("rov.z.5 H boot_us,v");
                l.onDatagram("rov.z.5 D " + session + "," + session);
            }
        }
        final TreeMap<String, String> f = files();
        assertEquals("boot_us,v\n0,0\n", f.get("rov_z.5.log.000"));
        assertEquals("boot_us,v\n1,1\n", f.get("rov_z.5.log.001"));
    }

    @Test
    public void rotationBySizeKeepsEveryRow() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 40)) {
            l.onDatagram("rov.s.1 H boot_us,v");
            for (int i = 0; i < 10; i++) {
                l.onDatagram("rov.s.1 D " + (1000 + i) + "," + i);
            }
        }
        final StringBuilder all = new StringBuilder();
        final TreeMap<String, String> f = files();
        assertTrue(f.size() > 1);
        for (String content : f.values()) {
            assertTrue(content.length() <= 40);
            assertTrue(content.startsWith("boot_us,v\n"));
            for (String line : content.split("\n")) {
                if (!line.equals("boot_us,v")) {
                    all.append(line).append(';');
                }
            }
        }
        assertEquals("1000,0;1001,1;1002,2;1003,3;1004,4;1005,5;1006,6;1007,7;1008,8;1009,9;", all.toString());
    }

    @Test
    public void malformedDatagramsAreCountedNotWritten() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.onDatagram("garbage");
            l.onDatagram("rov.x D 1,2");
            l.onDatagram("rov.x.notanumber D 1,2");
            l.onDatagram("rov.x.1 Q 1,2");
            l.onDatagram("");
            assertEquals(5, l.stats.badDatagrams);
        }
        assertTrue(files().isEmpty());
    }

    @Test
    public void phoneStreamsUseTheSamePath() throws IOException {
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            l.localRow("video_stat", 3, "boot_us,fps", false, "100,30");
            l.localRow("video_stat", 3, "boot_us,fps", false, "200,29");
        }
        assertEquals("boot_us,fps\n100,30\n200,29\n", files().get("phone_video_stat.3.log.000"));
    }

    @Test
    public void retentionDeletesOldestFirst() throws IOException {
        final File a = new File(tmp.toFile(), "old.1.log.000");
        final File b = new File(tmp.toFile(), "new.1.log.000");
        Files.write(a.toPath(), new byte[100]);
        Files.write(b.toPath(), new byte[100]);
        assertTrue(a.setLastModified(1000));
        assertTrue(b.setLastModified(2000));
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 0, 0)) {
            assertEquals(1, l.trim(tmp.toFile(), 150));
        }
        assertFalse(a.exists());
        assertTrue(b.exists());
    }

    @Test
    public void unwritableDirectoryCountsErrors() {
        final File blocked = new File(tmp.toFile(), "file");
        try {
            Files.write(blocked.toPath(), new byte[1]);
        } catch (IOException e) {
            throw new AssertionError(e);
        }
        try (CsvLogger l = new CsvLogger(new File(blocked, "sub"), 0, 0)) {  // a file where the directory should be
            l.onDatagram("rov.x.1 H boot_us,a");
            l.onDatagram("rov.x.1 D 1,1");
            assertEquals(1, l.stats.writeErrors);
            assertEquals(0, l.stats.rows);
        }
    }

    @Test
    public void sessionUsesRowCountAsLinesNotCharacters() throws IOException {
        final List<String> rows = new ArrayList<>();
        try (CsvLogger l = new CsvLogger(tmp.toFile(), 2, 0)) {
            l.onDatagram("rov.l.1 H boot_us,v");
            for (int i = 0; i < 5; i++) {
                l.onDatagram("rov.l.1 D " + i + "," + i);
                rows.add(i + "," + i);
            }
        }
        assertEquals(3, files().size());
    }
}
