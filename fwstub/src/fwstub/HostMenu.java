// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.awt.CheckboxMenuItem;
import java.awt.Menu;
import java.awt.MenuBar;
import java.awt.event.ItemEvent;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;
import java.util.Properties;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * What the car or a workshop sets from outside the unit, as a menu on the unit's window and
 * kept in host.properties on the sandbox drive (the unit's coding, here): the coding's skin
 * (vehicle variant and skin number), the light sensor's day / night, and the car's units. A
 * choice takes effect at once and is applied again at every start (run-up).
 *
 *   skin        highline | sport | touareg | skoda     (/RNS/app Variant, /RNS/app/HMI skin)
 *   daynight    Day | Night       the light sensor      (/system/settings DayNight, in Automatic)
 *   distance    km | miles                              (/system/settings DistanceUnit)
 *   temperature C | F                                   (/system/settings TemperatureUnit)
 *   language    de | en-gb | fr | ...                   (/system/settings Language)
 *   sd          the folder standing for the SD card      (fwstub.Media)
 *   disc        the folder standing for a data disc      (fwstub.Media; unset: the drive empty)
 */
final class HostMenu {
    private HostMenu() {}

    static final Path FILE = Paths.get(System.getProperty("fwstub.settings", "/host.properties"));
    static final Properties SETTINGS = new Properties();

    /** Skins: menu label, setting value, vehicle variant, skin number (ResourceRepository's
     *  table: VW variants with skin 0 HighLine, 1 Sport, 2 Touareg; Skoda's variants any skin). */
    static final String[][] SKINS = {
        {"VW HighLine", "highline", "1", "0"},
        {"VW Sport", "sport", "1", "1"},
        {"VW Touareg", "touareg", "1", "2"},
        {"Skoda", "skoda", "3", "0"},
    };

    /** The languages the firmware carries texts for (resources/VWModelTarget/<LCID>.bin,
     *  LabelManager's code -> LCID table): menu label, code. Unset, the firmware uses German. */
    static final String[][] LANGUAGES = {
        {"Deutsch", "de"}, {"English", "en-gb"}, {"Fran\u00e7ais", "fr"}, {"Italiano", "it"},
        {"Espa\u00f1ol", "es"}, {"Portugu\u00eas", "pt"}, {"Nederlands", "nl"}, {"Svenska", "sv"},
        {"Norsk", "no"}, {"Polski", "pl"}, {"\u010ce\u0161tina", "cs"}, {"T\u00fcrk\u00e7e", "tr"},
        {"\u0420\u0443\u0441\u0441\u043a\u0438\u0439", "ru"},
    };

    /** Registry changes go out on one thread of their own: the firmware's listeners run in the
     *  calling thread and may reach the menu manager (not the AWT thread, which shows the menu). */
    static final ExecutorService APPLY = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "fwstub host: settings");
        t.setDaemon(true);
        return t;
    });

    static {
        SETTINGS.setProperty("daynight", "Day");
        SETTINGS.setProperty("distance", "km");
        SETTINGS.setProperty("temperature", "C");
        if (Files.exists(FILE)) {
            try (InputStream in = Files.newInputStream(FILE)) {
                SETTINGS.load(in);
            } catch (IOException e) {
                Agent.note("host: settings", "cannot read " + FILE + ": " + e);
            }
        }
    }

    static void save() {
        try (OutputStream out = Files.newOutputStream(FILE)) {
            SETTINGS.store(out, "RNS510 Firmware Host: the unit's coding and the car's settings (the host's menu)");
        } catch (IOException e) {
            Agent.note("host: settings", "cannot write " + FILE + ": " + e);
        }
    }

    /** All settings into the registry (at run-up, after the firmware's registry is up). */
    static void applyAll() {
        String skin = SETTINGS.getProperty("skin");
        if (skin != null) applySkin(skin);
        applyDayNight();
        startDayNightFollower();
        applyString("system/settings", "DistanceUnit", SETTINGS.getProperty("distance"));
        applyString("system/settings", "TemperatureUnit", SETTINGS.getProperty("temperature"));
        String language = SETTINGS.getProperty("language");
        if (language != null) applyLanguage(language);
        String sd = SETTINGS.getProperty("sd");
        if (sd != null && new java.io.File(sd).isDirectory()) Media.insertSd(sd);
        String disc = SETTINGS.getProperty("disc");
        Media.insertDisc(disc != null && new java.io.File(disc).exists() ? disc : null);
    }

    /** The HMI's language: the registry value, which LabelManager reads at run-up; then its
     *  label table loaded again and the screen repainted, for a change while running (the
     *  registry listener of ResourceRepository handles day / night and skins, not the language). */
    static void applyLanguage(String code) {
        applyString("/system/settings", "Language", code);
        try {
            Class<?> rr = Class.forName("vdo.uis.rsm.ResourceRepository", true, Host.firmware);
            Object repo = rr.getMethod("getInstance").invoke(null);
            rr.getMethod("initializeLanguageOnRunUp").invoke(repo);
            java.awt.EventQueue.invokeLater(() -> {
                for (java.awt.Window w : java.awt.Window.getWindows()) repaintAll(w);
            });
            Agent.note("host: language", code);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: language " + code, "failed: " + c);
        }
    }

    static void repaintAll(java.awt.Component c) {
        c.repaint();
        if (c instanceof java.awt.Container)
            for (java.awt.Component k : ((java.awt.Container) c).getComponents()) repaintAll(k);
    }

    /**
     * Day or night. The HMI's SETUP -> Display -> Day / Night keeps the user's choice as
     * /system/settings HMIDayNight (0 automatic, 1 day, 2 night); for day or night the dimming
     * application writes DayNight itself. In automatic it takes the car's light (the vehicle
     * interface's dimming), which nothing feeds here: the host's light sensor (the menu's
     * daynight) stands in for it. Without a choice yet the light sensor applies too.
     */
    static String lastDayNight;

    static synchronized void applyDayNight() {
        int choice = -1;
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, Host.firmware);
            choice = (Integer) reg.getMethod("getRegistryValueAsInt", String.class, String.class).invoke(null, "system/settings", "HMIDayNight");
        } catch (Throwable ignored) {
        }
        if (choice == 1 || choice == 2) {        // the user's day or night: the HMI's own
            lastDayNight = null;
            return;
        }
        String value = SETTINGS.getProperty("daynight", "Day");
        if (!value.equals(lastDayNight)) {
            lastDayNight = value;
            applyString("/system/settings", "DayNight", value);
        }
    }

    static volatile boolean following;

    /** Watches the HMI's day / night choice (twice a second). */
    static void startDayNightFollower() {
        if (following) return;
        following = true;
        Thread t = new Thread(() -> {
            while (true) {
                Host.sleep(500);
                APPLY.execute(HostMenu::applyDayNight);
            }
        }, "fwstub host: day / night");
        t.setDaemon(true);
        t.start();
    }

    /**
     * The amplifier coding: the audio device (vdo.svc.mm.dev.audio AudioConfig) needs
     * /settings/audio AmplifierConstellation and AudioVariant (system registry), which the unit's coding
     * sets; without them its configuration is "not initialized", no channel set is chosen and
     * the volumes read 0. Unset, the host codes constellation 0 (one of the firmware's
     * SupportedConstellations 0, 1, 2, 6) and variant 0, during the services' run-up: after the
     * registry's (which reloads the registry from its database) and before the audio device's.
     */
    static void audioCoding() {
        try {
            // the node as the audio device takes it: the system registry's node("/settings/audio")
            // (RegistryHandler's getNode() of the same path gives another node)
            Class<?> ctx = Class.forName("vdo.uis.avt.UISetContext", true, Host.firmware);
            Object service = ctx.getMethod("getRegistryService").invoke(null);
            Class<?> svc = Class.forName("vdo.bsl.svc.reg.RegistryService", true, Host.firmware);
            Class<?> nodeType = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, Host.firmware);
            Object root = svc.getMethod("getSystemRegistry").invoke(service);
            Object node = nodeType.getMethod("node", String.class).invoke(root, "/settings/audio");
            for (String key : new String[]{"AmplifierConstellation", "AudioVariant"}) {
                int value = (Integer) nodeType.getMethod("getInt", String.class, int.class).invoke(node, key, -1);
                if (value < 0) {
                    nodeType.getMethod("putInt", String.class, int.class).invoke(node, key, 0);
                    Agent.note("host: amplifier coding", "/settings/audio " + key + " = " + nodeType.getMethod("getInt", String.class, int.class).invoke(node, key, -1));
                }
            }
            // the coded curve items of that constellation and variant, per amplifier id (0, 1):
            // /settings/audio/<constellation>/<amp>/<variant, hex> ByteArray, one byte per name of the
            // audio configuration's PackedCodingItems (VolumeCurveID, BalanceCurveID, ...,
            // CurveGainLoudness, ..., CurveSelectorEqualizer). The image has the curves
            // (/settings/audio/VolumeCurves/1 ...) but not these items, which the unit gets coded:
            // each curve and selector its first (1), each gain none (0).
            byte[] items = packedCodingItems();
            if (items == null) return;
            for (String amp : new String[]{"0", "1"}) {
                Object curves = nodeType.getMethod("node", String.class).invoke(root, "/settings/audio/0/" + amp + "/0");
                if (nodeType.getMethod("getByteArray", String.class, byte[].class).invoke(curves, "ByteArray", null) == null) {
                    nodeType.getMethod("putByteArray", String.class, byte[].class).invoke(curves, "ByteArray", items);
                    Agent.note("host: amplifier coding", "/settings/audio/0/" + amp + "/0 ByteArray = the first curves");
                }
            }
        } catch (Throwable t) {
            Agent.note("host: amplifier coding", "failed: " + t);
        }
    }

    /** The amplifier's curve items from the audio configuration's names, or null. */
    static byte[] packedCodingItems() throws Exception {
        Object admin = Host.service("org.osgi.service.cm.ConfigurationAdmin");
        if (admin == null) return null;
        Class<?> ca = Class.forName("org.osgi.service.cm.ConfigurationAdmin", true, Host.firmware);
        Object[] found = (Object[]) ca.getMethod("listConfigurations", String.class).invoke(admin, "(PackedCodingItems=*)");
        if (found == null || found.length == 0) return null;
        Class<?> cfg = Class.forName("org.osgi.service.cm.Configuration", true, Host.firmware);
        Object names = ((java.util.Dictionary<?, ?>) cfg.getMethod("getProperties").invoke(found[0])).get("PackedCodingItems");
        List<Object> list = new ArrayList<>();
        if (names instanceof Object[]) list.addAll(java.util.Arrays.asList((Object[]) names));
        else if (names instanceof java.util.Collection) list.addAll((java.util.Collection<?>) names);
        else if (names != null) for (String n : names.toString().split("[,\\s]+")) list.add(n);
        byte[] items = new byte[list.size()];
        for (int i = 0; i < items.length; i++) items[i] = (byte) (String.valueOf(list.get(i)).contains("Gain") ? 0 : 1);
        return items;
    }

    static void applySkin(String value) {
        for (String[] s : SKINS) {
            if (!s[1].equals(value)) continue;
            Host.registry(new String[]{"registry-int", "/RNS/app", "Variant", s[2]});
            Host.registry(new String[]{"registry-int", "/RNS/app/HMI", "skin", s[3]});
            return;
        }
        Agent.note("host: settings", "unknown skin " + value);
    }

    static void applyString(String path, String key, String value) {
        if (value != null) Host.registry(new String[]{"registry", path, key, value});
    }

    /** A setting changed in the menu: kept, then applied. */
    static void set(String key, String value, Runnable apply) {
        SETTINGS.setProperty(key, value);
        save();
        APPLY.execute(apply);
    }

    /** The menu bar for the unit's window. */
    static MenuBar create() {
        MenuBar bar = new MenuBar();
        HostMenu.bar = bar;

        Menu coding = new Menu("Coding");
        Menu skin = new Menu("Skin");
        List<CheckboxMenuItem> skins = new ArrayList<>();
        for (String[] s : SKINS)
            skins.add(choice(skin, skins, s[0], "skin", s[1], () -> applySkin(s[1])));
        coding.add(skin);
        Menu language = new Menu("Language");
        List<CheckboxMenuItem> languages = new ArrayList<>();
        for (String[] l : LANGUAGES)
            languages.add(choice(language, languages, l[0], "language", l[1], () -> applyLanguage(l[1])));
        coding.add(language);
        bar.add(coding);

        Menu car = new Menu("Car");
        Menu light = new Menu("Light sensor");
        List<CheckboxMenuItem> lights = new ArrayList<>();
        lights.add(choice(light, lights, "Day", "daynight", "Day", HostMenu::applyDayNight));
        lights.add(choice(light, lights, "Night", "daynight", "Night", HostMenu::applyDayNight));
        car.add(light);
        Menu distance = new Menu("Distance unit");
        List<CheckboxMenuItem> distances = new ArrayList<>();
        distances.add(choice(distance, distances, "Kilometres", "distance", "km", () -> applyString("system/settings", "DistanceUnit", "km")));
        distances.add(choice(distance, distances, "Miles", "distance", "miles", () -> applyString("system/settings", "DistanceUnit", "miles")));
        car.add(distance);
        Menu temperature = new Menu("Temperature unit");
        List<CheckboxMenuItem> temperatures = new ArrayList<>();
        temperatures.add(choice(temperature, temperatures, "Celsius", "temperature", "C", () -> applyString("system/settings", "TemperatureUnit", "C")));
        temperatures.add(choice(temperature, temperatures, "Fahrenheit", "temperature", "F", () -> applyString("system/settings", "TemperatureUnit", "F")));
        car.add(temperature);
        bar.add(car);

        Menu media = new Menu("Media");
        java.awt.MenuItem sdInsert = new java.awt.MenuItem("Insert SD card (folder)...");
        sdInsert.addActionListener(e -> {
            String folder = chooseFolder("Folder to use as the SD card", SETTINGS.getProperty("sd"));
            if (folder == null) return;
            Agent.note("host: menu", "SD card " + folder);
            SETTINGS.setProperty("sd", folder);
            save();
            APPLY.execute(() -> Media.insertSd(folder));
        });
        media.add(sdInsert);
        java.awt.MenuItem sdEject = new java.awt.MenuItem("Eject SD card");
        sdEject.addActionListener(e -> {
            Agent.note("host: menu", "SD card ejected");
            SETTINGS.remove("sd");
            save();
            APPLY.execute(Media::ejectSd);
        });
        media.add(sdEject);
        media.addSeparator();
        java.awt.MenuItem discInsert = new java.awt.MenuItem("Insert disc (folder or drive)...");
        discInsert.addActionListener(e -> {
            String folder = chooseFolder("Folder or drive (e.g. D:\\, a real disc) to use as the disc", SETTINGS.getProperty("disc"));
            if (folder == null) return;
            Agent.note("host: menu", "disc " + folder);
            SETTINGS.setProperty("disc", folder);
            save();
            APPLY.execute(() -> Media.insertDisc(folder));
        });
        media.add(discInsert);
        java.awt.MenuItem isoInsert = new java.awt.MenuItem("Insert disc (ISO image)...");
        isoInsert.addActionListener(e -> {
            javax.swing.JFileChooser chooser = new javax.swing.JFileChooser(SETTINGS.getProperty("disc"));
            chooser.setDialogTitle("DVD image to use as the disc");
            chooser.setFileFilter(new javax.swing.filechooser.FileNameExtensionFilter("Disc images (*.iso)", "iso"));
            if (chooser.showOpenDialog(null) != javax.swing.JFileChooser.APPROVE_OPTION) return;
            String iso = chooser.getSelectedFile().getAbsolutePath();
            Agent.note("host: menu", "disc " + iso);
            SETTINGS.setProperty("disc", iso);
            save();
            APPLY.execute(() -> Media.insertDisc(iso));
        });
        media.add(isoInsert);
        java.awt.MenuItem discEject = new java.awt.MenuItem("Eject disc");
        discEject.addActionListener(e -> {
            Agent.note("host: menu", "disc ejected");
            SETTINGS.remove("disc");
            save();
            APPLY.execute(() -> Media.insertDisc(null));
        });
        media.add(discEject);
        bar.add(media);
        return bar;
    }

    static MenuBar bar;   // the window's menu bar, once made

    static String chooseFolder(String title, String start) {
        javax.swing.JFileChooser chooser = new javax.swing.JFileChooser(start);
        chooser.setDialogTitle(title);
        chooser.setFileSelectionMode(javax.swing.JFileChooser.DIRECTORIES_ONLY);
        return chooser.showOpenDialog(null) == javax.swing.JFileChooser.APPROVE_OPTION ? chooser.getSelectedFile().getAbsolutePath() : null;
    }

    /** A key-file line "menu Coding/Language/English": that item picked, as by a click. */
    static void pick(String path) {
        java.awt.EventQueue.invokeLater(() -> {
            String[] parts = path.split("/");
            java.awt.MenuItem found = null;
            if (bar != null)
                for (int i = 0; i < bar.getMenuCount() && found == null; i++)
                    found = find(bar.getMenu(i), parts, 0);
            if (found == null || found instanceof Menu) {
                Agent.note("host: menu " + path, "no such item");
                return;
            }
            if (!(found instanceof CheckboxMenuItem)) {           // a plain item: its action
                java.awt.event.ActionEvent ev = new java.awt.event.ActionEvent(found, java.awt.event.ActionEvent.ACTION_PERFORMED, found.getActionCommand());
                for (java.awt.event.ActionListener l : found.getActionListeners()) l.actionPerformed(ev);
                return;
            }
            CheckboxMenuItem item = (CheckboxMenuItem) found;
            item.setState(true);
            for (java.awt.event.ItemListener l : item.getItemListeners())
                l.itemStateChanged(new ItemEvent(item, ItemEvent.ITEM_STATE_CHANGED, item, ItemEvent.SELECTED));
        });
    }

    static java.awt.MenuItem find(java.awt.MenuItem m, String[] parts, int i) {
        if (!m.getLabel().equals(parts[i])) return null;
        if (i == parts.length - 1) return m;
        if (!(m instanceof Menu)) return null;
        Menu menu = (Menu) m;
        for (int k = 0; k < menu.getItemCount(); k++) {
            java.awt.MenuItem r = find(menu.getItem(k), parts, i + 1);
            if (r != null) return r;
        }
        return null;
    }

    /** One choice of a group: ticked when it is the setting's value; picking it unticks the others. */
    static CheckboxMenuItem choice(Menu menu, List<CheckboxMenuItem> group, String label, String key, String value, Runnable apply) {
        CheckboxMenuItem item = new CheckboxMenuItem(label, value.equals(SETTINGS.getProperty(key)));
        item.addItemListener(e -> {
            for (CheckboxMenuItem other : group) other.setState(other == item);
            if (e.getStateChange() == ItemEvent.SELECTED || !item.getState()) item.setState(true);
            Agent.note("host: menu", label);
            set(key, value, apply);
        });
        menu.add(item);
        return item;
    }
}
