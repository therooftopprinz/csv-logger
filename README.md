# csv-logger

A small generic logger for CSV streams. Header-only C++17, no dependency beyond the standard
library, no printf and no floats in the formatting. It knows nothing about ESP32, schemas or
who provides the numbers.

```cpp
csv_logger::set_boot_number(5102);   // once at startup: an increasing number per boot of the board

// P4s: one datagram per line to a callback (USB channel, L3 upstream); nothing is stored
csv_logger c6_tx(datagram_helper("rov", "c6_tx", send_fn, mtu, ready_fn /*optional*/));
// hosts and tests: files with rotation
csv_logger c6_tx_f(file_helper("/var/log/winject", "c6_tx"));

c6_tx.set_header({"ether_pkt", "air_pkt", "dropped_tx_queue"});
c6_tx.set_mode(csv_logger::on_change);          // default every_row
c6_tx.set_max_size(1 << 20);                    // file sinks: rotate at 1 MiB ...
c6_tx.set_max_line(50000);                      // ... or 50000 rows

c6_tx.batch_begin();                            // stamps boot_us (hidden column 0)
c6_tx.column(0, s.ether_pkt);                   // 0 = the first user column
c6_tx.column(1, s.air_pkt);
c6_tx.column(2, csv_logger::fixed{-2930, 2});   // -29.30
c6_tx.batch_end();                              // exactly one row
```

* **Batching.** `column()` outside a batch writes a row of its own (so four calls are four lines);
  between `batch_begin()` and `batch_end()` it only stages, and `batch_end()` writes one row stamped
  with the time of `batch_begin()`. In `on_change` mode the row is written only if a value changed
  (the first row always is). The logger is locked from `batch_begin()` to `batch_end()`: keep a batch
  short and do not block in it. Batches do not nest (a nested `batch_begin()` drops the staged values
  and counts `unfinished_batches`).
* **Values.** Integers of any width (signed/unsigned), `bool`, `csv_logger::fixed{scaled, decimals}`,
  strings (RFC 4180 quoting; CR and LF become a space: one row is one line).
* **Boot number.** `set_boot_number()` before the first logger (asserted). It is part of every file
  name and datagram prefix.
* **Clock.** `csv_logger::set_clock(fn)`; default `steady_clock` in microseconds (esp_timer on the P4,
  so microseconds since boot).
* **Maintenance.** There is no thread. The host calls `csv_logger::maintain()` from its own tick (2 s
  on the P4s): datagram sinks resend the header every 60 s and the snapshot (the last row of an
  `on_change` logger) every 10 s and whenever the peer becomes ready, file sinks `fsync` every 5 s.

## File sink

`<dir>/<name>.<boot>.log.<NNN>`; NNN is the first unused number when a file is opened, then the
next one after every rotation (it widens past 999). A file starts with the header and, for an
`on_change` logger, the last row again, so every file stands alone. `set_max_size` limits the file
bytes, `set_max_line` the data rows (header and repeated row are exempt, so a tiny limit gives one
row per file, never an endless rotation). One `write()` per line; a failed write closes the file
(it may end in a partial line) and the next line starts a new one after a 1 s retry period. A
power cut leaves at most one partial last line in one file; a restart never appends to an old file.
The file system is a `csv_log::file_backend` (POSIX by default; the tests inject full disk,
short writes, EIO and power cut).

## Datagram sink

One line, one datagram: `<device>.<name>.<boot> <M> <csv line>` with `M`:

| M | meaning |
|---|---|
| `H` | header of an `every_row` logger (`boot_us,col,...`) |
| `C` | header of an `on_change` logger (the reader repeats the last row when it rotates a file) |
| `D` | data row |
| `S` | snapshot: the last row of an `on_change` logger, resent; a reader writes it only if it differs from the last row it wrote |

`send(data, len)` returns false when the datagram is refused or the peer is not ready; the line is
dropped and counted (`dropped_lines`), never buffered. A line longer than the MTU is dropped and
counted (`oversize_lines`), never truncated. `device` and `name` may contain `[A-Za-z0-9_-]`
(anything else becomes `_`): the reader splits the prefix at the dots, the boot number is the last.

## Counters

`csv_logger::stats()`: `rows, dropped_lines, oversize_lines, write_errors, rotations, connects,
unfinished_batches, stray_batch_ends, bad_columns, peer_ready`.

## Repo

* `include/csv_logger/` the library (`csv_logger.hpp`, `datagram_helper.hpp`, `file_helper.hpp`).
* `idf/csv_logger/` ESP-IDF component (include path only).
* `tests/` host tests (`ctest`): formatting, header, batching, modes, rotation by size and lines,
  numbering, on_change and repeat-on-rotate, fault injection, datagram drop / MTU / resends, and the
  golden files for the Android receiver (`tests/golden`, regenerate with `golden_gen tests/golden write`).
* `android/` the Java receiver and file writer `csvlogger.CsvLogger` (same naming, rotation and line
  format as the C++ file sink; it is Java, not Kotlin, because the Android app is pure Java). Tests:
  `android/run_tests.sh` (javac + JUnit 4, includes the golden files). The app carries a copy of the class.
* `tools/analyze.py` reads the files: summary, per-second rates, AIR vs DROP split of a window,
  boot_us to wall time through the `krono` stream. Tests: `python3 tools/test_analyze.py`.

Build and test on the host (memory-limited, like any build on this machine):

    systemd-run --user --scope -p MemoryMax=3G cmake -S . -B build && cmake --build build -j4 && ctest --test-dir build
