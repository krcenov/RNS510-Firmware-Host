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
 *   pdc         yes | no: parking sensors fitted          (fwstub.Car)
 *   speed       the car's speed, km/h                     (fwstub.Car)
 *   rvc         yes | no: a rear-view camera fitted       (/config RVCLow)
 *   tv          yes | no: the TV tuner (TV, AUX video)    (fwstub.Car)
 *   amp         builtin | dynaudio: the amplifier          (/settings/audio AmplifierConstellation 0 | 6)
 *   traffic     yes | no: simulated traffic messages     (fwstub.Traffic)
 *   rvcsource, tvsource, auxsource   a video input's picture: webcam | file:<path>  (fwstub.Playback)
 */
final class HostMenu {
    private HostMenu() {}

    static final Path FILE = Paths.get(System.getProperty("fwstub.settings", "/host.properties"));
    static final Properties SETTINGS = new Properties();

    /** Skins: menu label, setting value, vehicle variant, skin number (ResourceRepository's
     *  table: VW variants with skin 0 HighLine, 1 Sport, 2 Touareg; Skoda's variants any skin;
     *  the Phaeton's variants 66-69 any skin, on the RNS 810). */
    static final String[][] SKINS = {
        {"VW HighLine", "highline", "1", "0"},
        {"VW Sport", "sport", "1", "1"},
        {"VW Touareg", "touareg", "1", "2"},
        {"Skoda", "skoda", "3", "0"},
        {"VW Phaeton", "phaeton", "66", "0"},
    };

    /** Whether the firmware carries a skin's pictures (resources/VWModelTarget/<name>). */
    static boolean hasSkin(String name) {
        return java.nio.file.Files.isDirectory(Media.sandboxPath("/tffs0/data/resources/VWModelTarget/" + name));
    }

    /**
     * The skin used without a choice in host.properties: the firmware's own default, except
     * where its pictures are missing. The RNS 810's images carry only the Phaeton skin; its
     * newer firmwares fall back to it when the variant isn't coded, its older ones (0204, 1222)
     * to HighLine, and their screens drew "not drawn!" boxes.
     */
    static String defaultSkin() {
        return rns810() ? "phaeton" : null;
    }

    /** An RNS 810 firmware (the Phaeton's unit): its images carry the Phaeton skin and no other. */
    static boolean rns810() {
        return !hasSkin("HighLine") && hasSkin("Phaeton");
    }

    /** The languages the firmware carries texts for (resources/VWModelTarget/<LCID>.bin,
     *  LabelManager's code -> LCID table): menu label, code. The host's default is English (the
     *  firmware's own, with nothing set, is German). */
    static final String[][] LANGUAGES = {
        {"Deutsch", "de"}, {"English", "en-gb"}, {"Fran\u00e7ais", "fr"}, {"Italiano", "it"},
        {"Espa\u00f1ol", "es"}, {"Portugu\u00eas", "pt"}, {"Nederlands", "nl"}, {"Svenska", "sv"},
        {"Norsk", "no"}, {"Polski", "pl"}, {"\u010ce\u0161tina", "cs"}, {"T\u00fcrk\u00e7e", "tr"},
        {"\u0420\u0443\u0441\u0441\u043a\u0438\u0439", "ru"},
    };

    /** The menu's codes as locales (the navigation's mapping, ConfigurationServiceControlAdapter). */
    static final java.util.Map<String, String> LOCALES = java.util.Map.ofEntries(
        java.util.Map.entry("de", "de_DE"), java.util.Map.entry("en-gb", "en_GB"), java.util.Map.entry("fr", "fr_FR"),
        java.util.Map.entry("it", "it_IT"), java.util.Map.entry("es", "es_ES"), java.util.Map.entry("pt", "pt_PT"),
        java.util.Map.entry("nl", "nl_NL"), java.util.Map.entry("sv", "en_GB"), java.util.Map.entry("no", "no_NO"),
        java.util.Map.entry("pl", "pl_PL"), java.util.Map.entry("cs", "cs_CZ"), java.util.Map.entry("tr", "tr_TR"),
        java.util.Map.entry("ru", "ru_RU"));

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
        SETTINGS.setProperty("language", "en-gb");   // English unless the menu chose another (the firmware's own default is German)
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
        String skin = SETTINGS.getProperty("skin", defaultSkin());
        if (skin != null) applySkin(skin);
        applyDayNight();
        startDayNightFollower();
        applyString("system/settings", "DistanceUnit", SETTINGS.getProperty("distance"));
        applyString("system/settings", "TemperatureUnit", SETTINGS.getProperty("temperature"));
        String speedSetting = SETTINGS.getProperty("speed");
        Car.setSpeed(speedSetting != null ? Integer.parseInt(speedSetting) : 0);   // and the drive's speed followed
        applyLanguage(SETTINGS.getProperty("language"));
        String sd = SETTINGS.getProperty("sd");
        if (sd != null && new java.io.File(sd).isDirectory()) Media.insertSd(sd);
        else Media.emptySd();
        // the disc the launcher put in the drive at this start (--maps, or chosen; "-": none)
        // replaces the one kept from the last session: it goes in as any disc does, so a map disc
        // gets the unit's checks and, with another map on the hard disk, its question
        String start = System.getProperty("fwstub.startdisc", "");
        if (!start.isEmpty()) {
            if (start.equals("-")) SETTINGS.remove("disc");
            else SETTINGS.setProperty("disc", start);
            save();
        }
        String disc = SETTINGS.getProperty("disc");
        String discPath = disc != null && disc.startsWith(Media.AUDIO_CD) ? disc.substring(Media.AUDIO_CD.length()) : disc;
        Media.changeDisc(discPath != null && new java.io.File(discPath).exists() ? disc : null);
    }

    /** One disc into the drive (null: ejected), kept for the next start when the drive took it:
     *  a map disc goes to navigation (its checks and its install question), any other to the
     *  media player (Media.changeDisc). */
    static void putDisc(String disc) {
        if (!Media.changeDisc(disc)) return;
        if (disc == null) SETTINGS.remove("disc");
        else SETTINGS.setProperty("disc", disc);
        save();
    }

    /** The HMI's language: the registry value, which LabelManager reads at run-up; then its
     *  label table loaded again and the screen repainted, for a change while running (the
     *  registry listener of ResourceRepository handles day / night and skins, not the language). */
    static void applyLanguage(String code) {
        languageBeforeRunUp();   // the registry keys, saved (the run-up's registry reload drops earlier writes)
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

    /**
     * The language into the system registry before run-up, and saved: the Language application
     * (vdo.rns.app.lang) reads /system/settings Language at its run-up and gives it to the rest,
     * the navigation (its texts and voice) among them; written later (applyAll) only the HMI's
     * labels would follow, and unsaved it was gone at the next start.
     */
    static void languageBeforeRunUp() {
        String code = SETTINGS.getProperty("language", "en-gb");
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, Host.firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, Host.firmware);
            Object node = reg.getMethod("getRegistryNode", String.class).invoke(null, "/system/settings");
            if (node == null) { Agent.note("host: language", "no /system/settings"); return; }
            Object now = rn.getMethod("getString", String.class, String.class).invoke(node, "Language", null);
            if (!code.equals(now)) {
                rn.getMethod("putString", String.class, String.class).invoke(node, "Language", code);
                rn.getMethod("flush").invoke(node);
            }
            // ... and the resource system's default locale (/cmn language; vdo.mex ResImpl), which
            // the navigation's settings take its language from
            Object cmn = reg.getMethod("getRegistryNode", String.class).invoke(null, "/cmn");
            String locale = LOCALES.getOrDefault(code, "en_GB");
            Object was = cmn == null ? null : rn.getMethod("getString", String.class, String.class).invoke(cmn, "language", null);
            if (cmn != null && !locale.equals(was)) {
                rn.getMethod("putString", String.class, String.class).invoke(cmn, "language", locale);
                rn.getMethod("flush").invoke(cmn);
            }
            Agent.note("host: language", code + " / " + locale + (code.equals(now) && locale.equals(was) ? "" : " (written, was " + now + " / " + was + ")"));
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: language", "failed: " + c);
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
            // the amplifier the menu codes: the built-in one (constellation 0) or the Dynaudio sound
            // system's external one (6, the firmware's bapamp channel set and fwstub.Most's amplifier)
            String amp = SETTINGS.getProperty("amp");
            int constellation = "dynaudio".equals(amp) ? 6 : 0;
            for (String key : new String[]{"AmplifierConstellation", "AudioVariant"}) {
                int value = (Integer) nodeType.getMethod("getInt", String.class, int.class).invoke(node, key, -1);
                int want = key.equals("AmplifierConstellation") ? constellation : 0;
                if (value < 0 || (key.equals("AmplifierConstellation") && amp != null && value != want)) {
                    nodeType.getMethod("putInt", String.class, int.class).invoke(node, key, want);
                    Agent.note("host: amplifier coding", "/settings/audio " + key + " = " + nodeType.getMethod("getInt", String.class, int.class).invoke(node, key, -1));
                }
            }
            // the coded curve items of that constellation and variant, per amplifier id (0, 1):
            // /settings/audio/<constellation>/<amp>/<variant, hex> ByteArray, one byte per name of the
            // audio configuration's PackedCodingItems (VolumeCurveID, BalanceCurveID, ...,
            // CurveGainLoudness, ..., CurveSelectorEqualizer). The image has the curves
            // (/settings/audio/VolumeCurves/1 ...) but not these items, which the unit gets coded:
            // each curve and selector its first (1), each gain none (0). The Dynaudio amplifier
            // (constellation 6, amplifier 0) takes its volume and tone in steps (volume 0..255, the
            // tone -128..127), the curves 2 (volume 0..30 -> 0..240, tone -9..9 -> -108..108); in
            // the others' 1/100 dB its volume clamps to 0 and it stays silent.
            for (String a : new String[]{"0", "1"}) {
                byte[] items = packedCodingItems(constellation == 6 && a.equals("0"));
                if (items == null) return;
                String path = "/settings/audio/" + constellation + "/" + a + "/0";
                Object curves = nodeType.getMethod("node", String.class).invoke(root, path);
                Object had = nodeType.getMethod("getByteArray", String.class, byte[].class).invoke(curves, "ByteArray", null);
                if (!(had instanceof byte[]) || !java.util.Arrays.equals((byte[]) had, items)) {
                    nodeType.getMethod("putByteArray", String.class, byte[].class).invoke(curves, "ByteArray", items);
                    Agent.note("host: amplifier coding", path + " ByteArray = " + java.util.Arrays.toString(items));
                }
            }
        } catch (Throwable t) {
            Agent.note("host: amplifier coding", "failed: " + t);
        }
    }

    /**
     * The rear-view camera coding: a camera wired to the unit's own video input (the parking
     * application's "RVC low", /config RVCLow in the system registry, read at its run-up). With
     * it, reverse gear shows the camera's picture, which the host takes from a webcam or a video
     * file (the menu's choice, fwstub.Playback).
     */
    static void cameraCoding() {
        try {
            Class<?> ctx = Class.forName("vdo.uis.avt.UISetContext", true, Host.firmware);
            Object service = ctx.getMethod("getRegistryService").invoke(null);
            Class<?> svc = Class.forName("vdo.bsl.svc.reg.RegistryService", true, Host.firmware);
            Class<?> nodeType = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, Host.firmware);
            Object root = svc.getMethod("getSystemRegistry").invoke(service);
            Object node = nodeType.getMethod("node", String.class).invoke(root, "/config");
            boolean on = "yes".equals(SETTINGS.getProperty("rvc"));
            nodeType.getMethod("putBoolean", String.class, boolean.class).invoke(node, "RVCLow", on);
            nodeType.getMethod("flush").invoke(node);
            Agent.note("host: camera coding", "/config RVCLow = " + on);
        } catch (Throwable t) {
            Agent.note("host: camera coding", "failed: " + t);
        }
    }

    /** Curves with a version in steps (curve 2), for an amplifier that takes steps (BAP). */
    static final java.util.Set<String> STEP_CURVES = java.util.Set.of("VolumeCurveID", "BalanceCurveID", "DimensionCurveID",
                                                                       "BassCurveID", "MidrangeCurveID", "TrebleCurveID");

    /** The amplifier's curve items from the audio configuration's names, or null; steps: the
     *  curves in steps where there are such. */
    static byte[] packedCodingItems(boolean steps) throws Exception {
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
        for (int i = 0; i < items.length; i++) {
            String n = String.valueOf(list.get(i)).trim();
            items[i] = (byte) (n.contains("Gain") ? 0 : steps && STEP_CURVES.contains(n) ? 2 : 1);
        }
        return items;
    }

    static void applySkin(String value) {
        for (String[] s : SKINS) {
            if (!s[1].equals(value)) continue;
            // the registry keys (taken at once where they exist), and the coding they come from
            // (firmwares that create them from it at start, e.g. the RNS 810's 0204)
            Host.registry(new String[]{"registry-int", "/RNS/app", "Variant", s[2]});
            Host.registry(new String[]{"registry-int", "/RNS/app/HMI", "skin", s[3]});
            Nvr.skinCoding(Integer.parseInt(s[2]), Integer.parseInt(s[3]));
            Agent.note("host: skin", s[0] + " (variant " + s[2] + ", skin " + s[3] + ")");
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
            if (!s[1].equals("phaeton") || hasSkin("Phaeton"))
                skins.add(choice(skin, skins, s[0], "skin", s[1], () -> applySkin(s[1])));
        coding.add(skin);
        Menu language = new Menu("Language");
        List<CheckboxMenuItem> languages = new ArrayList<>();
        for (String[] l : LANGUAGES)
            languages.add(choice(language, languages, l[0], "language", l[1], () -> applyLanguage(l[1])));
        coding.add(language);
        CheckboxMenuItem pdc = new CheckboxMenuItem("Parking sensors (PDC)", !"no".equals(SETTINGS.getProperty("pdc")));
        pdc.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("pdc", on ? "yes" : "no");
            save();
            Car.pdc = on;   // the car's equipment: read by the unit at its next start
        });
        coding.add(pdc);
        CheckboxMenuItem rvc = new CheckboxMenuItem("Rear-view camera", "yes".equals(SETTINGS.getProperty("rvc")));
        rvc.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("rvc", on ? "yes" : "no");
            save();
            APPLY.execute(HostMenu::cameraCoding);   // read by the unit at its next start
        });
        coding.add(rvc);
        CheckboxMenuItem tvItem = new CheckboxMenuItem("TV tuner (TV, AUX video)", "yes".equals(SETTINGS.getProperty("tv")));
        tvItem.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("tv", on ? "yes" : "no");
            save();
            Car.tv = on;   // the car's equipment: read by the unit at its next start
        });
        coding.add(tvItem);
        CheckboxMenuItem mfl = new CheckboxMenuItem("Multifunction steering wheel (MFL)", Car.mfl);
        mfl.addItemListener(e -> {
            Car.mfl = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("mfl", Car.mfl ? "yes" : "no");
            save();
            APPLY.execute(() -> Car.status(Car.SETUP, Car.CONTROL_ELEMENTS_CONFIG));   // the unit hears it at once
        });
        coding.add(mfl);
        CheckboxMenuItem scc = new CheckboxMenuItem("Wiper stalk buttons (SCC)", Car.scc);
        scc.addItemListener(e -> {
            Car.scc = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("scc", Car.scc ? "yes" : "no");
            save();
            APPLY.execute(() -> Car.status(Car.SETUP, Car.CONTROL_ELEMENTS_CONFIG));
        });
        coding.add(scc);
        Menu ampMenu = new Menu("Amplifier");
        List<CheckboxMenuItem> amps = new ArrayList<>();
        amps.add(choice(ampMenu, amps, "Built-in", "amp", "builtin", () -> Agent.note("host: amplifier", "built-in (from the next start)")));
        amps.add(choice(ampMenu, amps, "Dynaudio (external)", "amp", "dynaudio", () -> Agent.note("host: amplifier", "Dynaudio (from the next start)")));
        if (SETTINGS.getProperty("amp") == null) amps.get(0).setState(true);
        coding.add(ampMenu);
        CheckboxMenuItem phone = new CheckboxMenuItem("Phone box (UHV Premium, the PC's Bluetooth)", "yes".equals(SETTINGS.getProperty("phone")));
        phone.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("phone", on ? "yes" : "no");
            save();
            Agent.note("host: phone box", (on ? "fitted" : "removed") + " (from the next start)");
        });
        coding.add(phone);
        Menu clusterMenu = new Menu("Instrument cluster");
        List<CheckboxMenuItem> clusters = new ArrayList<>();
        for (String[] k : Cluster.KINDS)
            clusters.add(choice(clusterMenu, clusters, k[1], "cluster", k[0],
                                () -> Agent.note("host: instrument cluster", k[1] + " (from the next start)")));
        if (SETTINGS.getProperty("cluster") == null) clusters.get(1).setState(true);
        coding.add(clusterMenu);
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
        car.addSeparator();
        Menu speed = new Menu("Speed");
        List<CheckboxMenuItem> speeds = new ArrayList<>();
        for (int kmh : new int[]{0, 10, 30, 50, 80, 100, 130, 160}) {
            String v = String.valueOf(kmh);
            speeds.add(choice(speed, speeds, kmh + " km/h", "speed", v, () -> Car.setSpeed(kmh)));
        }
        car.add(speed);
        CheckboxMenuItem reverse = new CheckboxMenuItem("Reverse gear", false);   // not kept: the car starts in neutral
        reverse.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            APPLY.execute(() -> Car.setReverse(on));
        });
        car.add(reverse);
        Menu clusterPage = new Menu("Cluster page");
        ClusterView.PAGE_ITEMS.clear();
        for (int k = 0; k < ClusterView.PAGE_NAMES.length; k++) {
            int inst = ClusterView.PAGE_IDS[k];
            ClusterView.PAGE_ITEMS.add(choice(clusterPage, ClusterView.PAGE_ITEMS, ClusterView.PAGE_NAMES[k], "clusterpage",
                                              ClusterView.PAGE_KEYS[k], () -> { Cluster.show(inst); ClusterView.repaint(); }));
        }
        if (SETTINGS.getProperty("clusterpage") == null) ClusterView.PAGE_ITEMS.get(0).setState(true);
        car.add(clusterPage);
        java.awt.MenuItem warmer = new java.awt.MenuItem("Climate: warmer (left)");
        warmer.addActionListener(e -> APPLY.execute(() -> Car.changeTemperature(5)));
        car.add(warmer);
        java.awt.MenuItem cooler = new java.awt.MenuItem("Climate: cooler (left)");
        cooler.addActionListener(e -> APPLY.execute(() -> Car.changeTemperature(-5)));
        car.add(cooler);
        CheckboxMenuItem traffic = new CheckboxMenuItem("Traffic messages (simulated)", "yes".equals(SETTINGS.getProperty("traffic")));
        traffic.addItemListener(e -> {
            boolean v = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("traffic", v ? "yes" : "no");
            save();
            Traffic.setOn(v);
        });
        car.add(traffic);
        car.addSeparator();
        car.add(videoChoice("Rear-view camera picture", "rvcsource", true));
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
            String folder = chooseFolder("Folder or drive (e.g. D:\\, a real disc) to use as the disc: a map disc, a data disc "
                                         + "(e.g. MP3s), or an audio CD (a real one, or a folder of .wav / .flac tracks)", SETTINGS.getProperty("disc"));
            if (folder == null) return;
            Agent.note("host: menu", "disc " + folder);
            APPLY.execute(() -> putDisc(folder));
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
            APPLY.execute(() -> putDisc(iso));
        });
        media.add(isoInsert);
        java.awt.MenuItem discEject = new java.awt.MenuItem("Eject disc");
        discEject.addActionListener(e -> {
            Agent.note("host: menu", "disc ejected");
            APPLY.execute(() -> putDisc(null));
        });
        media.add(discEject);
        media.addSeparator();
        media.add(videoChoice("TV picture", "tvsource", false));
        media.add(videoChoice("AUX picture", "auxsource", false));
        media.addSeparator();
        Menu tuner = new Menu("Radio tuner");
        CheckboxMenuItem simulated = new CheckboxMenuItem("Simulated stations", true);
        simulated.addItemListener(e -> simulated.setState(true));   // the only tuner so far
        tuner.add(simulated);
        CheckboxMenuItem sdr = new CheckboxMenuItem("SDR receiver (not yet implemented)", false);
        sdr.setEnabled(false);
        tuner.add(sdr);
        media.add(tuner);
        media.addSeparator();
        // the unit's checks of the map disc (navserver/disccheck.cpp): navserver reads this
        // setting at its start, so it applies from the next start
        CheckboxMenuItem discCheck = new CheckboxMenuItem("Check the map disc as the unit does", !"no".equals(SETTINGS.getProperty("disccheck")));
        discCheck.addItemListener(e -> {
            boolean on = e.getStateChange() == ItemEvent.SELECTED;
            SETTINGS.setProperty("disccheck", on ? "yes" : "no");
            save();
            Agent.note("host: map disc checks", (on ? "on" : "off") + " (from the next start)");
        });
        media.add(discCheck);
        media.addSeparator();
        // Install a map from the SD card (the folder, or a subfolder that holds files.cfg): navserver
        // checks it as the unit does and copies it to the hard disk in the background; it is used
        // from the next start, as the unit runs the map it copied to its hard disk.
        java.awt.MenuItem mapInstall = new java.awt.MenuItem("Install map from SD card (folder)...");
        mapInstall.addActionListener(e -> {
            String start = SETTINGS.getProperty("mapsd", SETTINGS.getProperty("sd"));   // the last SD map folder
            String folder = chooseFolder("Folder (the SD card, or its map folder) that holds the map (files.cfg)", start);
            if (folder == null) return;
            String map = findMap(folder);
            if (map == null) {
                javax.swing.JOptionPane.showMessageDialog(null, "No map (files.cfg) in that folder or its subfolders.",
                                                          "RNS510 Firmware Host", javax.swing.JOptionPane.WARNING_MESSAGE);
                return;
            }
            SETTINGS.setProperty("mapsd", folder);
            save();
            APPLY.execute(() -> {
                String r = Media.navAsk("installmap " + map);
                Agent.note("host: install map from SD", map + ": " + (r == null ? "navigation not running" : r.trim()));
                if (r == null) Media.tell("Navigation is not running, so the map cannot be copied now.", true);
                else if (r.startsWith("ok")) Media.tell("Copying the map to the hard disk:\n" + map
                    + "\n\nIt is used from the next start, as the unit uses the map it copied to its hard disk.", false);
                else if (r.startsWith("busy")) Media.tell("A map is being copied to the hard disk. Try again when it has finished.", true);
                else if (r.startsWith("refused")) Media.tell("The unit would refuse this map:\n" + map
                    + "\n\nFailed checks:\n" + r.substring(r.indexOf('\n') + 1), true);
                else Media.tell("No map that navigation can read in:\n" + map, true);
            });
        });
        media.add(mapInstall);
        bar.add(media);
        bar.add(PhoneMenu.create());
        return bar;
    }

    static MenuBar bar;   // the window's menu bar, once made

    /**
     * A video input's picture (fwstub.Playback.videoInput): none, the PC's webcam (the camera
     * only), or a video file; kept as the setting key: "webcam" or "file:" and the path.
     */
    static Menu videoChoice(String label, String key, boolean webcam) {
        Menu m = new Menu(label);
        List<CheckboxMenuItem> group = new ArrayList<>();
        String now = SETTINGS.getProperty(key, "");
        CheckboxMenuItem none = new CheckboxMenuItem("None", now.isEmpty());
        CheckboxMenuItem cam = webcam ? new CheckboxMenuItem("Webcam", now.equals("webcam")) : null;
        CheckboxMenuItem file = new CheckboxMenuItem("Video file...", now.startsWith("file:"));
        group.add(none);
        if (cam != null) group.add(cam);
        group.add(file);
        Runnable mark = () -> {
            String v = SETTINGS.getProperty(key, "");
            none.setState(v.isEmpty());
            if (cam != null) cam.setState(v.equals("webcam"));
            file.setState(v.startsWith("file:"));
        };
        none.addItemListener(e -> { SETTINGS.remove(key); save(); mark.run(); Playback.videoInputsChanged(); });
        if (cam != null) cam.addItemListener(e -> { SETTINGS.setProperty(key, "webcam"); save(); mark.run(); Playback.videoInputsChanged(); });
        file.addItemListener(e -> {
            javax.swing.JFileChooser chooser = new javax.swing.JFileChooser(SETTINGS.getProperty(key, "").replaceFirst("^file:", ""));
            chooser.setDialogTitle(label + ": video file");
            if (chooser.showOpenDialog(null) == javax.swing.JFileChooser.APPROVE_OPTION) {
                SETTINGS.setProperty(key, "file:" + chooser.getSelectedFile().getAbsolutePath());
                save();
                Playback.videoInputsChanged();
            }
            mark.run();
        });
        m.add(none);
        if (cam != null) m.add(cam);
        m.add(file);
        return m;
    }

    /** The map in a folder: the folder itself if it holds files.cfg, else the first subfolder
     *  (one level) that does; null if none. (An SD map may sit in its own folder on the card.) */
    static String findMap(String folder) {
        java.io.File f = new java.io.File(folder);
        if (new java.io.File(f, "files.cfg").isFile()) return f.getAbsolutePath();
        java.io.File[] subs = f.listFiles(java.io.File::isDirectory);
        if (subs != null) {
            java.util.Arrays.sort(subs);
            for (java.io.File sub : subs)
                if (new java.io.File(sub, "files.cfg").isFile()) return sub.getAbsolutePath();
        }
        return null;
    }

    static String chooseFolder(String title, String start) {
        javax.swing.JFileChooser chooser = new javax.swing.JFileChooser(start);
        chooser.setDialogTitle(title);
        chooser.setFileSelectionMode(javax.swing.JFileChooser.DIRECTORIES_ONLY);
        return chooser.showOpenDialog(null) == javax.swing.JFileChooser.APPROVE_OPTION ? chooser.getSelectedFile().getAbsolutePath() : null;
    }

    /** A key-file line "menu Coding/Language/English": that item picked, as by a click (a check
     *  item toggled). */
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
            // a check item: toggled, as by a click (a choice's item stays chosen: its group keeps one)
            CheckboxMenuItem item = (CheckboxMenuItem) found;
            boolean on = !item.getState();
            item.setState(on);
            for (java.awt.event.ItemListener l : item.getItemListeners())
                l.itemStateChanged(new ItemEvent(item, ItemEvent.ITEM_STATE_CHANGED, item, on ? ItemEvent.SELECTED : ItemEvent.DESELECTED));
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
