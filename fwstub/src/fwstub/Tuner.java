// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.ByteArrayOutputStream;
import java.util.ArrayList;
import java.util.List;

/**
 * The unit's AM/FM tuner (function block AmFmIbocTuner: the internal block 0xF3, instance
 * 0x20; vdo.p2.most.amfmiboctuner, driven by the radio's vdo.mm.p2), played by the host with
 * simulated stations that play tones (mediaserver). A real tuner (an SDR) comes later.
 *
 * The radio's requests (Set, op 0) and the tuner's answers (Status, op 12):
 *   SwitchBand (525) [range, PI (word), kHz (long)], SelectFrequency (513) [kHz], SelectPICode
 *   (516) [PI, kHz] (a station from the list),
 *   Search (520) [kHz, up]: answered with CurrentReceiver (512) [state (0 tuned), kHz, PI,
 *   range (0 FM, 1 MW), AF PI], FrequencyInfo (514) [kHz, 0, 0, global quality, RDS quality]
 *   and RdsStationInfo (517) [PI, 0, 0, kHz, PS name, PTY, TP, AF support, regional, TMC];
 *   the radio sends a request again every second until CurrentReceiver comes.
 *   FMListAction (544) 0 (build) / 1 (get): the FM list as FMListEntry (545) [mode 1 (add),
 *   position from 1, count, PI, kHz, PS name, PTY, TP, quality]; the list is done when the
 *   position is the count; unasked (the unit's second tuner scans in the background) the
 *   radio takes them too, so the lists go out when it registers. AMListAction (552) likewise with AMListEntry (553) [.., kHz, quality].
 *   SourceActivity (259, a method) [source, mode: 0 off, 1 / 2 on]: confirmed with the same;
 *   the station's tone plays while it is on.
 *   Settings (ReceiverSetting 522, SearchConfiguration 519, AnnounceConfiguration 560): their
 *   status is what was set.
 * Strings: a coding byte, the bytes, a 0.
 */
final class Tuner {
    private Tuner() {}

    static final int FBLOCK = 0xF3, INST = 0x20;
    static final int SOURCE_ACTIVITY = 259, CURRENT_RECEIVER = 512, SELECT_FREQUENCY = 513, FREQUENCY_INFO = 514, SELECT_PICODE = 516,
                     RDS_STATION_INFO = 517, SEARCH_CONFIGURATION = 519, SEARCH = 520, CANCEL_OPERATION = 521,
                     RECEIVER_SETTING = 522, WAVE_RANGES = 524, SWITCH_BAND = 525, FMLIST_ACTION = 544, FMLIST_ENTRY = 545,
                     AMLIST_ACTION = 552, AMLIST_ENTRY = 553, ANNOUNCE_CONFIGURATION = 560;
    static final byte OP_STATUS = 0x0C;
    static final int RANGE_FM = 0, RANGE_MW = 1;

    /** A simulated station: its range, frequency (kHz), PI code, name and tone (mediaserver's pattern). */
    static final class Station {
        final int range, khz, pi, tone;
        final String name;
        Station(int range, int khz, int pi, String name, int tone) { this.range = range; this.khz = khz; this.pi = pi; this.name = name; this.tone = tone; }
    }

    static final List<Station> STATIONS = List.of(
        new Station(RANGE_FM, 88100, 0xD301, "HOST FM", 0),
        new Station(RANGE_FM, 91400, 0xD302, "TONE FM", 1),
        new Station(RANGE_FM, 94800, 0xD303, "SINE 948", 2),
        new Station(RANGE_FM, 99000, 0xD304, "CHORDS", 3),
        new Station(RANGE_FM, 103600, 0xD305, "ARPEGGIO", 4),
        new Station(RANGE_FM, 107200, 0xD306, "NIGHT FM", 5),
        new Station(RANGE_MW, 594, 0, "", 6),
        new Station(RANGE_MW, 828, 0, "", 7),
        new Station(RANGE_MW, 1287, 0, "", 8));

    static volatile int range = RANGE_FM, khz = 88100, device;
    static volatile boolean active;

    static boolean handles(int fblock, int inst) {
        return fblock == FBLOCK && inst == INST;
    }

    static Station at(int range, int khz) {
        for (Station s : STATIONS) if (s.range == range && Math.abs(s.khz - khz) < (range == RANGE_FM ? 50 : 5)) return s;
        return null;
    }

    static final boolean TRACE = System.getProperty("fwstub.trace", "").contains("tuner");

    static boolean send(int dev, int fblock, int inst, int fkt, int op, byte[] d) {
        device = dev;
        if (TRACE) Agent.note("host: tuner", "unit -> " + fkt + " op " + op + " " + hex(d));
        if (fkt == 1) {                                     // notifications: [control, device, the functions]
            if (op == 0 && d != null && d.length >= 3 && d[0] == 0 && d.length == 3) {   // all of them
                report();
                list(RANGE_FM);   // the background tuner's station lists, as a real tuner reports them unasked
                list(RANGE_MW);
            }
            else if (op == 0 && d != null && d.length >= 5 && d[0] != 3)                          // 3: no longer
                for (int i = 3; i + 1 < d.length; i += 2) status(((d[i] & 0xFF) << 8) | (d[i + 1] & 0xFF));
            return true;
        }
        if (op == 1) { status(fkt); return true; }
        switch (fkt) {
            case SWITCH_BAND:                               // [range, PI, kHz]
                if (d != null && d.length >= 7) tune(d[0] & 0xFF, (int) u32(d, 3));
                break;
            case SELECT_FREQUENCY:
                if (d != null && d.length >= 4) tune(range, (int) u32(d, 0));
                break;
            case SELECT_PICODE: {                           // [PI, kHz]: the station with that PI (the list's choice)
                if (d != null && d.length >= 6) {
                    int pi = ((d[0] & 0xFF) << 8) | (d[1] & 0xFF), k = (int) u32(d, 2);
                    for (Station st : STATIONS) if (st.range == RANGE_FM && st.pi == pi) k = st.khz;
                    tune(RANGE_FM, k);
                }
                break;
            }
            case SEARCH:                                    // [kHz, up]: the next station that way
                if (d != null && d.length >= 5) search((int) u32(d, 0), d[4] != 0);
                break;
            case FMLIST_ACTION: list(RANGE_FM); break;
            case AMLIST_ACTION: list(RANGE_MW); break;
            case RECEIVER_SETTING: case SEARCH_CONFIGURATION: case ANNOUNCE_CONFIGURATION:
                if (d != null) reply(fkt, d.clone());
                break;
            case CANCEL_OPERATION: report(); break;
            case SOURCE_ACTIVITY:                           // [source, mode: 0 off, 1 / 2 on]: confirmed
                if (d != null && d.length >= 2) {
                    active = d[1] != 0;
                    Agent.note("host: tuner", active ? "on" : "off");
                    reply(fkt, new byte[]{d[0], d[1]});
                    sound();
                }
                break;
            default:
                Agent.note("host: tuner", "unit -> " + fkt + " op " + op + " " + hex(d));
        }
        return true;
    }

    static void tune(int r, int k) {
        if (r != RANGE_FM && r != RANGE_MW) r = RANGE_FM;
        if (k <= 0) k = r == RANGE_FM ? 87500 : 531;
        range = r;
        khz = k;
        report();
        sound();
    }

    static void search(int from, boolean up) {
        Station best = null;
        for (Station s : STATIONS) {
            if (s.range != range) continue;
            boolean ahead = up ? s.khz > from : s.khz < from;
            if (ahead && (best == null || (up ? s.khz < best.khz : s.khz > best.khz))) best = s;
        }
        if (best == null)                                   // round the band's end
            for (Station s : STATIONS)
                if (s.range == range && (best == null || (up ? s.khz < best.khz : s.khz > best.khz))) best = s;
        if (best != null) tune(range, best.khz);
    }

    /** The tuner's state after a change: where it is and what it hears. */
    static void report() {
        status(CURRENT_RECEIVER);
        status(FREQUENCY_INFO);
        if (range == RANGE_FM) status(RDS_STATION_INFO);
    }

    static void status(int fkt) {
        Station s = at(range, khz);
        int pi = s == null ? 0 : s.pi;
        switch (fkt) {
            case CURRENT_RECEIVER:
                reply(fkt, cat(new byte[]{0}, be(khz, 4), be(pi, 2), new byte[]{(byte) range}, be(pi, 2)));
                break;
            case FREQUENCY_INFO:
                reply(fkt, cat(be(khz, 4), new byte[]{0, 0, (byte) (s == null ? 5 : 90), (byte) (s == null ? 0 : 90)}));
                break;
            case RDS_STATION_INFO:
                if (range == RANGE_FM)
                    reply(fkt, cat(be(pi, 2), new byte[]{0, 0}, be(khz, 4), Phone.str(s == null ? "" : s.name), new byte[]{10, 0, 1, 0, 0}));
                break;
            default: break;
        }
    }

    /** A station list: each entry added, from position 1. */
    static void list(int r) {
        List<Station> l = new ArrayList<>();
        for (Station s : STATIONS) if (s.range == r) l.add(s);
        for (int i = 0; i < l.size(); i++) {
            Station s = l.get(i);
            byte[] head = {1, (byte) (i + 1), (byte) l.size()};
            if (r == RANGE_FM) reply(FMLIST_ENTRY, cat(head, be(s.pi, 2), be(s.khz, 4), Phone.str(s.name), new byte[]{10, 0, 90}));
            else reply(AMLIST_ENTRY, cat(head, be(s.khz, 4), new byte[]{90}));
        }
    }

    /** The tone of the station tuned to, while the tuner's source plays. */
    static void sound() {
        Station s = at(range, khz);
        Playback.send(active && s != null ? "radio " + s.tone : "radio off");
    }

    static void reply(int fkt, byte[] d) {
        int dev = device;
        if (TRACE) Agent.note("host: tuner", "tuner -> " + fkt + " " + hex(d));
        Most.REPLIES.execute(() -> Most.reply(dev, FBLOCK, INST, fkt, OP_STATUS, d));
    }

    static long u32(byte[] d, int i) {
        return ((long) (d[i] & 0xFF) << 24) | ((d[i + 1] & 0xFF) << 16) | ((d[i + 2] & 0xFF) << 8) | (d[i + 3] & 0xFF);
    }

    static byte[] be(int v, int n) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) (v >> (8 * (n - 1 - i)));
        return b;
    }

    static byte[] cat(byte[]... parts) {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        for (byte[] p : parts) b.writeBytes(p);
        return b.toByteArray();
    }

    static String hex(byte[] d) {
        StringBuilder h = new StringBuilder();
        for (int i = 0; d != null && i < d.length && i < 64; i++) h.append(String.format("%02x", d[i]));
        return h.toString();
    }
}
