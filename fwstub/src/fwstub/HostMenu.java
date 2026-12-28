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
 *   daynight    Day | Night                             (/system/settings DayNight)
 *   distance    km | miles                              (/system/settings DistanceUnit)
 *   temperature C | F                                   (/system/settings TemperatureUnit)
 *   language    de | en-gb | fr | ...                   (/system/settings Language)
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
        applyString("/system/settings", "DayNight", SETTINGS.getProperty("daynight"));
        applyString("system/settings", "DistanceUnit", SETTINGS.getProperty("distance"));
        applyString("system/settings", "TemperatureUnit", SETTINGS.getProperty("temperature"));
        String language = SETTINGS.getProperty("language");
        if (language != null) applyLanguage(language);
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
        lights.add(choice(light, lights, "Day", "daynight", "Day", () -> applyString("/system/settings", "DayNight", "Day")));
        lights.add(choice(light, lights, "Night", "daynight", "Night", () -> applyString("/system/settings", "DayNight", "Night")));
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
        return bar;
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
