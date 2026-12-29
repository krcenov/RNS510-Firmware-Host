// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

/**
 * The car's instrument cluster display (function block InstrumentClusterDisplay, 0xE0): the
 * unit's cluster manager (vdo.rns.app.icdmgr; ICDDisplayDeviceStateMachine per instance) draws
 * its screens for it and sends them as DDP data. One instance per page of the cluster's menu:
 * 0x10 navigation, 0x12 audio, 0x13 compass.
 *
 * The talk, as the cluster: FBlockAvailability 0 (available); DisplayConfig (command set, display
 * type, 14 line-height bytes: only kept by the unit), DisplayStatus (initialized, the display
 * area's two bytes, width, height: the size is the kind of display, ICDDisplayType),
 * DisplayControl and ShowMenu (1: this page is shown). With the page shown and the display
 * initialized the unit asks for the display (TransferDisplayControl 1: granted), then sends the
 * page's layout as DDP streams (TransmitDisplayData, each confirmed). AppShowMenu (the unit
 * wants its page shown) and ChangeHeading are confirmed.
 */
final class Cluster {
    private Cluster() {}

    static final int FBLOCK = 0xE0, NAV = 0x10, AUDIO = 0x12, COMPASS = 0x13;
    static final int FBLOCK_AVAILABILITY = 512, DISPLAY_CONTROL = 513, TRANSFER_DISPLAY_CONTROL = 514, INFO_TYPE = 517,
                     DISPLAY_CONFIG = 518, DISPLAY_STATUS = 519, SHOW_MENU = 528, APP_SHOW_MENU = 529, CHANGE_HEADING = 530,
                     TRANSMIT_DISPLAY_DATA = 531;
    static final byte OP_PROCESSING = 0x0B, OP_STATUS = 0x0C;

    /** The kinds of cluster display (Coding: Instrument cluster): setting, label, width, height. */
    static final String[][] KINDS = {
        {"none", "None", "0", "0"},
        {"highline", "Highline (110 x 91)", "110", "91"},
        {"premium", "Premium, colour (288 x 131)", "288", "131"},
        {"pq46", "PQ46 strip (110 x 24)", "110", "24"},
        {"pq35", "PQ35 strip (45 x 24)", "45", "24"},
    };

    static String kind() {
        String k = HostMenu.SETTINGS.getProperty("cluster", "highline");
        for (String[] r : KINDS) if (r[0].equals(k)) return k;
        return "highline";
    }

    static int[] size() {
        for (String[] r : KINDS) if (r[0].equals(kind())) return new int[]{Integer.parseInt(r[2]), Integer.parseInt(r[3])};
        return new int[]{110, 91};
    }

    /** The page the cluster shows (the driver's choice in its menu). */
    static volatile int shown = ClusterView.savedPage();

    static boolean handles(int fblock, int inst) {
        return fblock == FBLOCK && (inst == NAV || inst == AUDIO || inst == COMPASS) && !"none".equals(kind());
    }

    static final boolean TRACE = System.getProperty("fwstub.trace", "").contains("cluster");
    /** The device id each page's messages came with (its replies carry it). */
    static final java.util.Map<Integer, Integer> DEVICE = new java.util.concurrent.ConcurrentHashMap<>();

    /** The driver picks a page in the cluster's menu: it tells each page whether it is shown. */
    static void show(int inst) {
        shown = inst;
        for (int i : new int[]{NAV, AUDIO, COMPASS}) {
            Integer dev = DEVICE.get(i);
            if (dev != null) status(dev, i, SHOW_MENU);
        }
    }

    static boolean send(int dev, int fblock, int inst, int fkt, int op, byte[] data) {
        DEVICE.put(inst, dev);
        if (fkt == 1) {                                  // notifications: [1, device (word), the functions (words)]
            if (op == 0 && data != null && data.length >= 5 && data[0] == 1)
                for (int i = 3; i + 1 < data.length; i += 2) status(dev, inst, ((data[i] & 0xFF) << 8) | (data[i + 1] & 0xFF));
            return true;
        }
        if (op == 1) { status(dev, inst, fkt); return true; }
        switch (fkt) {
            case TRANSFER_DISPLAY_CONTROL:               // the unit takes the display: granted
                reply(dev, inst, fkt, OP_STATUS, new byte[]{1});
                break;
            case APP_SHOW_MENU:                          // the unit wants its page shown
                shown = inst;
                reply(dev, inst, fkt, OP_STATUS, new byte[]{1});
                for (int i : new int[]{NAV, AUDIO, COMPASS}) status(dev, i, SHOW_MENU);
                break;
            case CHANGE_HEADING:
                reply(dev, inst, fkt, OP_STATUS, new byte[]{0});
                break;
            case TRANSMIT_DISPLAY_DATA: {
                if (TRACE) {
                    StringBuilder h = new StringBuilder();
                    for (int i = 0; data != null && i < data.length; i++) h.append(String.format("%02x", data[i]));
                    Agent.note("host: cluster", Integer.toHexString(inst) + " display data " + h);
                }
                ClusterView.apply(inst, data);
                reply(dev, inst, fkt, OP_STATUS, new byte[]{0});
                break;
            }
            default: {
                StringBuilder h = new StringBuilder();
                for (int i = 0; data != null && i < data.length && i < 64; i++) h.append(String.format("%02x", data[i]));
                Agent.note("host: cluster", "unit -> " + Integer.toHexString(inst) + " " + fkt + " op " + op + " " + h);
            }
        }
        return true;
    }

    static void status(int dev, int inst, int fkt) {
        int[] s = size();
        byte[] d;
        switch (fkt) {
            case FBLOCK_AVAILABILITY: d = new byte[]{0}; break;
            case DISPLAY_CONTROL: d = new byte[]{0}; break;
            case INFO_TYPE: d = new byte[]{0}; break;
            case DISPLAY_CONFIG: d = new byte[16]; break;
            case DISPLAY_STATUS: d = new byte[]{1, 0, 0, (byte) (s[0] >> 8), (byte) s[0], (byte) (s[1] >> 8), (byte) s[1]}; break;
            case SHOW_MENU: d = new byte[]{(byte) (shown == inst ? 1 : 0)}; break;
            default: return;
        }
        reply(dev, inst, fkt, OP_STATUS, d);
    }

    static void reply(int dev, int inst, int fkt, byte op, byte[] d) {
        Most.REPLIES.execute(() -> Most.reply(dev, FBLOCK, inst, fkt, op, d));
    }
}
