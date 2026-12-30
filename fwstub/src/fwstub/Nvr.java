// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.HexFormat;
import java.util.Map;
import java.util.Properties;
import java.util.TreeMap;

/**
 * The unit's non-volatile coding store (NVR), behind the ECU data service
 * (vdo.sf.diag.configadaptor.EcuDataServiceImpl): registry values coded with
 * RegIdWriteProperty="NVR" in CP_Coding.xml are written to it and read back from it by
 * item id (firmware up to 2680 keeps e.g. system/uiset/MenuManager NormalRunDown,
 * CurrentMenuMK2 and InitialContext there). Kept in the sandbox's nvr.properties, so the
 * values outlive a run as they do on the unit.
 */
final class Nvr {
    private Nvr() {}

    private static final Map<String, byte[]> ITEMS = new TreeMap<>();
    private static File file;

    /** The item's key: its id and whether it is a system (1) or user (2) item. */
    private static String key(int id, int flags) {
        return Integer.toHexString(id) + "/" + (flags & 3);
    }

    private static synchronized void load() {
        if (file != null) return;
        file = new File(System.getProperty("fwstub.sandbox", "."), "nvr.properties");
        if (file.isFile()) {
            Properties p = new Properties();
            try (FileInputStream in = new FileInputStream(file)) {
                p.load(in);
                for (String k : p.stringPropertyNames()) ITEMS.put(k, HexFormat.of().parseHex(p.getProperty(k)));
            } catch (Exception e) {
                Agent.note("host: NVR", "can't read " + file + ": " + e);
            }
        }
        // the skin's coding, before the firmware first reads it (its pictures load at start)
        String skin = HostMenu.SETTINGS.getProperty("skin", HostMenu.defaultSkin());
        if (skin != null && !ITEMS.containsKey(key(SKIN, 1))) {
            for (String[] s : HostMenu.SKINS) if (s[1].equals(skin)) skinCoding(Integer.parseInt(s[2]), Integer.parseInt(s[3]));
        }
    }

    /** The skin's coding items (CP_Coding.xml): /RNS/app Variant (0x0B17, 4 bytes) and
     *  /RNS/app/HMI skin (0x0061, 1 byte), read-only keys the registry takes from here. */
    static final int SKIN = 0x0061, VARIANT = 0x0B17;

    static synchronized void skinCoding(int variant, int skin) {
        load();
        ITEMS.put(key(VARIANT, 1), new byte[]{(byte) (variant >> 24), (byte) (variant >> 16), (byte) (variant >> 8), (byte) variant});
        ITEMS.put(key(SKIN, 1), new byte[]{(byte) skin});
        save();
    }

    private static void save() {
        Properties p = new Properties();
        ITEMS.forEach((k, v) -> p.setProperty(k, HexFormat.of().formatHex(v)));
        try (FileOutputStream out = new FileOutputStream(file)) {
            p.store(out, "the unit's NVR coding store (item id/system or user: bytes)");
        } catch (Exception e) {
            Agent.note("host: NVR", "can't write " + file + ": " + e);
        }
    }

    /** setRegistryData(id, data, flags, create type, 0): 0 = written. */
    static synchronized int set(int id, byte[] data, int flags) {
        load();
        ITEMS.put(key(id, flags), data == null ? new byte[0] : data.clone());
        save();
        return 0;
    }

    /** getRegistryData(id, flags, size): the item's bytes (to size), null if never written. */
    static synchronized byte[] get(int id, int flags, int size) {
        load();
        byte[] v = ITEMS.get(key(id, flags));
        if (v == null) return null;
        if (size <= 0 || size == v.length) return v.clone();
        byte[] r = new byte[size];
        System.arraycopy(v, 0, r, 0, Math.min(size, v.length));
        return r;
    }

    /** getItemSize(id, flags): the item's length, 0 if never written. */
    static synchronized int size(int id, int flags) {
        load();
        byte[] v = ITEMS.get(key(id, flags));
        return v == null ? 0 : v.length;
    }

    /** deleteRegistryItem(id, flags). */
    static synchronized boolean delete(int id, int flags) {
        load();
        boolean had = ITEMS.remove(key(id, flags)) != null;
        if (had) save();
        return had;
    }
}
