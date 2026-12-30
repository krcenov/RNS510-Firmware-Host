// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.lang.reflect.Constructor;
import java.util.*;
import java.util.concurrent.*;
import java.util.function.Function;

/**
 * The car / native side of the firmware: natives marked "host" in the rules
 * call apply({key, this, args...}). Messages the native layer would deliver
 * are queued here; a reading native blocks until one arrives.
 */
public class Host implements Function<Object[], Object> {
    /** Power messages for PowerWrapperImpl.getPwrMsg(): 0 suspend, 1 shutdown, 2 run-up (full power). */
    static final BlockingQueue<Integer> PWR = new LinkedBlockingQueue<>();
    /** IPC messages for IPCMessageDispatcher.getIPCMessage(): builders run with the caller's class loader. */
    static final BlockingQueue<Function<ClassLoader, Object>> IPC = new LinkedBlockingQueue<>();
    /** The car's power-mode states (PowerWrapperImpl.getStatesFromNative()). */
    static volatile String[][] states = {{"AUTOMode", "2"}, {"PowerMode", "19"}, {"PhoneMode", "0"}, {"UserMode", "1"}};

    static {
        // The car powers the unit up and reports its power modes once the software is
        // up: after the start sequence (the firmware's "Aggregator" thread has ended).
        Thread t = new Thread(() -> {
            waitForStartup();
            startupOver = true;
            Agent.note("host: start sequence over", "sending suspend, run-up and power modes");
            HostMenu.languageBeforeRunUp();           // the unit's language, read by its Language application at run-up
            PWR.add(0);                               // from suspend ...
            sleep(3000);
            PWR.add(2);                               // ... to run-up (full power: the devices go to D0)
            sleep(3000);
            initialContext();                         // the context showing when the unit was switched off
            lifecycleRunUp(false);                    // the native lifecycle manager: services to D0
            allContextsAvailable();                   // ... and at the end of run-up: every context may show
            initialContext();
            sleep(2000);
            javaAnimations();                         // widget animations played by the firmware's Java player
            Most.up();                                // the car's MOST bus: the network and its devices
            Media.hardDisk();                         // the unit's hard disk (its music partition)
            HostMenu.applyAll();                      // the coding and the car's settings (host.properties)
            normalRunDown();                          // the unit was switched off normally last time
                                                      // (read when the HMI turns on; the user registry is up now)
            mediaSourceIds();                         // the media sources' data source ids (from the next start)
            unitHardware();                           // the unit's drives: SD slot, hard disk (from the next start)
            metaBroadcastSources();                   // the radio's sources for its presets (from the next start)
            IPC.add(Host::triggerMessage);
            keyInput();                               // hard keys from the key file
            touchInput();                             // touches from the touch file
            touchClicks();                            // the touch screen's click (Setup: acoustic touch screen)
            Bezel.show();                             // the unit's front: the screen in the bezel photo, its buttons and knobs
            sleep(5000);
            lifecycleRunUp(true);                     // the lazy services, once the HMI is up (the SD card's content scan)
        }, "fwstub host: car");
        t.setDaemon(true);
        t.start();
    }

    /** The firmware's start sequence is over (its "Aggregator" thread has ended). */
    static volatile boolean startupOver;

    /** The firmware's class loader (the caller of the first native the host serves). */
    static volatile ClassLoader firmware;

    /**
     * What the unit's native lifecycle manager does at run-up through JLAX:
     * vdo.fwa.impl.jlax.LAXAdaptor.performAction(receptor id, 2 = run-up/D0, params)
     * for every service in BootConfig/JLAXServiceMapping.properties (numeric order);
     * as an extended power service (params {1}) if it is one, else as a plain one.
     * The lazy ones (vdo.svc.media.LazySDNexusPowerManager: the SD card's content scan) run
     * up later, once the HMI is on: lazy = true runs those, false all others. Run up with the
     * rest, the scan's request (made when the card arrives, after run-up) would wait forever.
     */
    static void lifecycleRunUp(boolean lazy) {
        try {
            ClassLoader cl = firmware;
            if (cl == null) { Agent.note("host: lifecycle", "no firmware class loader yet"); return; }
            Class<?> lax = Class.forName("vdo.fwa.impl.jlax.LAXAdaptor", true, cl);
            java.lang.reflect.Method act = lax.getDeclaredMethod("performAction", int.class, int.class, int[].class);
            act.setAccessible(true);
            String path = System.getProperty("vdo.fwa.jlax.rcptid2pid.properties.file.path",
                                             "/tffs0/data/BootConfig/JLAXServiceMapping.properties");
            TreeMap<Integer, String> ids = new TreeMap<>();
            for (String line : java.nio.file.Files.readAllLines(java.nio.file.Paths.get(path))) {
                java.util.regex.Matcher m = java.util.regex.Pattern.compile("^\\s*(\\d+)\\s*:\\s*(\\S+)").matcher(line);
                if (m.find()) ids.put(Integer.parseInt(m.group(1)), m.group(2));
            }
            // like the unit's lifecycle manager, services run up in parallel branches: each on its
            // own thread, waited for at most 5 s (navigation waits for the navigation engine)
            int ok = 0, waiting = 0;
            ids.entrySet().removeIf(e -> e.getValue().contains("Lazy") != lazy);
            for (Map.Entry<Integer, String> e : ids.entrySet()) {
                // the amplifier coding: after the registry's run-up (it reloads the registry) and
                // before the audio device's, which reads it
                if (e.getValue().equals("vdo.svc.mm.dev.audio")) {
                    HostMenu.audioCoding();
                    HostMenu.cameraCoding();          // ... and the camera's, before the parking application reads it
                }
                boolean[] done = {false};
                Thread t = new Thread(() -> {
                    try {
                        done[0] = (Boolean) act.invoke(null, e.getKey(), 2, new int[]{1});
                        if (!done[0]) done[0] = (Boolean) act.invoke(null, e.getKey(), 2, null);
                    } catch (Throwable x) {
                        Agent.note("host: run-up of " + e.getValue(), "failed: " + x);
                    }
                }, "fwstub lifecycle: " + e.getValue());
                t.setDaemon(true);
                t.start();
                t.join(5000);
                if (t.isAlive()) { waiting++; Agent.note("host: run-up of " + e.getKey() + " " + e.getValue(), "still running after 5 s"); }
                else if (done[0]) ok++;
            }
            Agent.note("host: lifecycle run-up" + (lazy ? " (lazy)" : ""), ok + " of " + ids.size() + " services to D0, " + waiting + " still running");
        } catch (Throwable t) {
            Agent.note("host: lifecycle run-up", "failed: " + t);
        }
    }

    /**
     * The lifecycle manager's last run-up step: the menu manager's dependency manager
     * (JLAX service AppDependencyManager) gets power state D0 with parameter 99, "all
     * contexts available"; until then the menus of contexts not yet reported up (e.g.
     * navigation) stay behind their "is being activated" pop-ups.
     */
    static void allContextsAvailable() {
        try {
            Class<?> lax = Class.forName("vdo.fwa.impl.jlax.LAXAdaptor", true, firmware);
            java.lang.reflect.Method act = lax.getDeclaredMethod("performAction", int.class, int.class, int[].class);
            act.setAccessible(true);
            String path = System.getProperty("vdo.fwa.jlax.rcptid2pid.properties.file.path",
                                             "/tffs0/data/BootConfig/JLAXServiceMapping.properties");
            for (String line : java.nio.file.Files.readAllLines(java.nio.file.Paths.get(path))) {
                java.util.regex.Matcher m = java.util.regex.Pattern.compile("^\\s*(\\d+)\\s*:\\s*AppDependencyManager\\b").matcher(line);
                if (m.find()) {
                    Object r = act.invoke(null, Integer.parseInt(m.group(1)), 2, new int[]{99});
                    Agent.note("host: all contexts available", "AppDependencyManager (" + m.group(1) + "): " + r);
                    return;
                }
            }
            Agent.note("host: all contexts available", "no AppDependencyManager in " + path);
        } catch (Throwable t) {
            Agent.note("host: all contexts available", "failed: " + t);
        }
    }

    /**
     * Mark the last switch-off as normal, as the firmware's own run-down does
     * (registry system/uiset/MenuManager NormalRunDown = true). Otherwise the
     * menu manager restores the menu saved at the (abnormal) end of the last
     * run, and with none saved it shows nothing; normal run-up sends
     * SystemEvent_HMI_ON and the welcome handler picks the first screen.
     */
    /** The main context restored at power-on (registry system/uiset/MenuManager InitialContext,
     *  read by the AHA application at run-up): 0 navigation, 1 map, 2 traffic, 3 audio,
     *  4 phone, 5 radio (the default when unset). fwstub.context sets it (default 0). */
    static void initialContext() {
        try {
            int ctx = Integer.getInteger("fwstub.context", 0);
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            reg.getMethod("setRegistryValueAsInt", String.class, String.class, int.class)
               .invoke(null, "system/uiset/MenuManager", "InitialContext", ctx);
            Agent.note("host: registry", "InitialContext = " + ctx);
        } catch (Throwable t) {
            Agent.note("host: registry InitialContext", "failed: " + t);
        }
    }

    /**
     * Widget animations (button presses, pop-ups): with registry system/uiset
     * NEW_ANIMATION_ENABLED the firmware hands them to WindML through rendering hints
     * and waits for its callback before acting on the press; Java 2D ignores those
     * hints, so the firmware's own Java animation player (the setting off) plays them.
     */
    static void javaAnimations() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            reg.getMethod("setRegistryValueAsBoolean", String.class, String.class, boolean.class)
               .invoke(null, "system/uiset", "NEW_ANIMATION_ENABLED", false);
            Class.forName("vdo.uis.wdg.AnimationManager", true, firmware).getMethod("initializeAnimationManager").invoke(null);
            Agent.note("host: registry", "NEW_ANIMATION_ENABLED = false (Java animation player)");
        } catch (Throwable t) {
            Agent.note("host: registry NEW_ANIMATION_ENABLED", "failed: " + t);
        }
    }

    static void normalRunDown() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            reg.getMethod("setRegistryValueAsBoolean", String.class, String.class, boolean.class)
               .invoke(null, "system/uiset/MenuManager", "NormalRunDown", true);
            Agent.note("host: registry", "NormalRunDown = true");
        } catch (Throwable t) {
            Agent.note("host: registry NormalRunDown", "failed: " + t);
        }
    }

    /** The firmware's key entry, vdo.rns.uii.eventdisp.EventDispatchService (an OSGi service). */
    static volatile Object eventService;

    static synchronized Object eventService() throws Exception {
        if (eventService == null) eventService = service("vdo.rns.uii.eventdisp.EventDispatchService");
        return eventService;
    }

    /** A firmware OSGi service by class name (through the JLAX adaptor's bundle context); null if none. */
    static Object service(String name) throws Exception {
        Class<?> lax = Class.forName("vdo.fwa.impl.jlax.LAXAdaptor", true, firmware);
        java.lang.reflect.Method gbc = lax.getDeclaredMethod("getBundleContext");
        gbc.setAccessible(true);
        Object ctx = gbc.invoke(null);
        Class<?> bc = Class.forName("org.osgi.framework.BundleContext", true, firmware);
        Object ref = bc.getMethod("getServiceReference", String.class).invoke(ctx, name);
        if (ref == null) return null;
        return bc.getMethod("getService", Class.forName("org.osgi.framework.ServiceReference", true, firmware)).invoke(ctx, ref);
    }

    /**
     * The media sources' data source ids. The media player (app MMP) finds its sources in the
     * registry (/app/MMP/sources/<name>, key ID = the JMF data source id) and pairs each with
     * the multimedia layer's presentation space configuration of the same name (configuration
     * admin, factory MEXICO_MULTIMEDIA: NAME, DATASOURCE). The firmware's registry has the ids
     * of some sources (DAB, MDI, the phone, AV) but not of the ones that depend on the unit's
     * hardware -- the tuner (FM, AM, RadioTP), the drive (CD, DVD, MP3), TV, the camera, Aux;
     * on the unit those come from outside the Java application. Without them those sources are
     * never created (the radio has no radio source, and none of its controls). This fills each
     * missing id from the configuration named after the source and saves the registry: the media
     * player reads its sources while the firmware starts, so they take effect from the next start.
     */
    /** The drives a source plays from (keys DriveID, DriveID2, ...; the media player builds
     *  a drive wrapper for each, and MP3's source object needs them), as firmware 2680's
     *  registry has them: MP3 files from the disc, the SD card and the hard disk; the CD
     *  changer on the MOST bus; CD audio and DVD video from the disc drive (the source manager's autoplay, which starts the
     *  card's music when it is put in, is made only once the changer's source exists, changer or not). */
    static final java.util.Map<String, String[]> SOURCE_DRIVES = java.util.Map.of(
        "MP3", new String[]{"Internal.Drive.DVD", "Internal.Drive.SD", "Internal.Drive.HD"},
        "CDCPlayer", new String[]{"Internal.Drive.CDC"},
        "CDPlayer", new String[]{"Internal.Drive.DVD"},
        "DVDVideo", new String[]{"Internal.Drive.DVD"});

    /** Sources whose configuration has another name: the rear-view camera's is RVCPS. */
    static final java.util.Map<String, String> SOURCE_CONFIGS = java.util.Map.of("RVCVideo", "RVCPS");

    static void mediaSourceIds() {
        try {
            Object cm = service("org.osgi.service.cm.ConfigurationAdmin");
            if (cm == null) { Agent.note("host: media sources", "no configuration admin"); return; }
            Class<?> cmi = Class.forName("org.osgi.service.cm.ConfigurationAdmin", true, firmware);
            Class<?> ci = Class.forName("org.osgi.service.cm.Configuration", true, firmware);
            Object[] confs = (Object[]) cmi.getMethod("listConfigurations", String.class)
                                           .invoke(cm, "(service.factoryPid=MEXICO_MULTIMEDIA)");
            java.util.Map<String, String> source = new java.util.TreeMap<>();
            for (Object c : confs == null ? new Object[0] : confs) {
                java.util.Dictionary<?, ?> d = (java.util.Dictionary<?, ?>) ci.getMethod("getProperties").invoke(c);
                Object n = d == null ? null : d.get("NAME"), ds = d == null ? null : d.get("DATASOURCE");
                if (n != null && ds != null) source.put(n.toString(), ds.toString());
            }
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
            Object sources = reg.getMethod("getRegistryNode", String.class).invoke(null, "/app/MMP/sources");
            if (sources == null) { Agent.note("host: media sources", "no /app/MMP/sources"); return; }
            String[] names = (String[]) rn.getMethod("childrenNames").invoke(sources);
            java.util.List<String> written = new java.util.ArrayList<>(), unknown = new java.util.ArrayList<>();
            for (String name : names == null ? new String[0] : names) {
                Object node = rn.getMethod("getNode", String.class).invoke(sources, name);
                String[] drives = SOURCE_DRIVES.get(name);
                for (int i = 0; drives != null && i < drives.length; i++) {
                    String key = i == 0 ? "DriveID" : "DriveID" + (i + 1);
                    if (rn.getMethod("getString", String.class, String.class).invoke(node, key, null) == null) {
                        rn.getMethod("putString", String.class, String.class).invoke(node, key, drives[i]);
                        written.add(name + " " + key + "=" + drives[i]);
                    }
                }
                Object id = rn.getMethod("getString", String.class, String.class).invoke(node, "ID", null);
                if (id != null) continue;
                // the configuration named after the source: the name itself, or with the
                // firmware's suffixes (MDI: MDIps, DAB: DABPS, FM: FMaps), as the ids it has show
                String ds = SOURCE_CONFIGS.containsKey(name) ? source.get(SOURCE_CONFIGS.get(name)) : null;
                for (String suffix : new String[]{"", "ps", "aps", "PS"})
                    if (ds == null) ds = source.get(name + suffix);
                if (ds == null) { unknown.add(name); continue; }
                rn.getMethod("putString", String.class, String.class).invoke(node, "ID", ds);
                written.add(name + "=" + ds);
            }
            if (!written.isEmpty()) rn.getMethod("flush").invoke(sources);
            Agent.note("host: media sources", (written.isEmpty() ? "all ids present" : "ids written (from the next start): " + written) +
                                              (unknown.isEmpty() ? "" : "; no configuration for " + unknown));
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: media sources", "failed: " + c);
        }
    }

    /**
     * The unit's hardware as its native side records it in the system registry, /config:
     * SdCardCount (SD slots) and HardDisk (1 = fitted). The source manager reads them when it
     * starts (EntVarianceSvcImpl): without an SD slot it never plays a card's music
     * (MP3.isMediaAvailableOnSD) and takes the card as analysed before it is. Written once
     * and saved, so they hold from the next start.
     */
    static void unitHardware() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
            Object config = reg.getMethod("getRegistryNode", String.class).invoke(null, "/config");
            if (config == null) { Agent.note("host: unit hardware", "no /config"); return; }
            java.util.List<String> written = new java.util.ArrayList<>();
            for (String[] kv : new String[][]{{"SdCardCount", "1"}, {"HardDisk", "1"}}) {
                int now = (Integer) rn.getMethod("getInt", String.class, int.class).invoke(config, kv[0], -1);
                if (now == -1) {
                    rn.getMethod("putInt", String.class, int.class).invoke(config, kv[0], Integer.parseInt(kv[1]));
                    written.add(kv[0] + "=" + kv[1]);
                }
            }
            if (!written.isEmpty()) rn.getMethod("flush").invoke(config);
            Agent.note("host: unit hardware", written.isEmpty() ? "known" : "written (from the next start): " + written);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: unit hardware", "failed: " + c);
        }
    }

    /**
     * The meta broadcast source (vdo.app.mm.meta.broadcast: the stations of the broadcast
     * sources together, the radio's presets) reads its sources and renderers from
     * /app/MetaBroadcastSource (keys source..., renderer...), which on the unit come from
     * outside the Java application, as the sources' ids do. Without them it has no sources
     * (VirtualSourceV2.init fails), the radio no preset module, and its band choice fails
     * (BandModule.setSelectedBand). Written once, from the next start: the radio (its
     * stations' source, Virtual.Radio) to the loudspeakers, as /app/VirtualRadioSource names
     * its renderer.
     */
    /** The identity of the radio's stations (RadioStation, StationGroupWrapper): the virtual
     *  radio source, FM and AM together. A preset is kept under its station's source. */
    static final String RADIO_IDENTITY = "Virtual.Radio";

    static void metaBroadcastSources() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
            Object node = reg.getMethod("getRegistryNode", String.class).invoke(null, "/app/MetaBroadcastSource");
            if (node == null) { Agent.note("host: broadcast sources", "no /app/MetaBroadcastSource"); return; }
            java.lang.reflect.Method get = rn.getMethod("getString", String.class, String.class);
            if (RADIO_IDENTITY.equals(get.invoke(node, "source1", null)) && get.invoke(node, "source2", null) == null) {
                Agent.note("host: broadcast sources", "known");
                return;
            }
            java.lang.reflect.Method put = rn.getMethod("putString", String.class, String.class);
            String[] keys = (String[]) rn.getMethod("keys").invoke(node);
            for (String k : keys == null ? new String[0] : keys)   // an earlier host's FM and AM entries
                if (k.startsWith("source")) rn.getMethod("remove", String.class).invoke(node, k);
            put.invoke(node, "source1", RADIO_IDENTITY);
            put.invoke(node, "renderer1", "AudioRendererSpeakers");
            rn.getMethod("flush").invoke(node);
            Agent.note("host: broadcast sources", "written (from the next start): " + RADIO_IDENTITY);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: broadcast sources", "failed: " + c);
        }
    }

    /** Hard-key events go out in order on one thread (not the AWT thread). */
    static final ExecutorService KEYS = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "fwstub host: hard keys");
        t.setDaemon(true);
        return t;
    });

    /** A hard-key event, e.g. HK_Navi_Pressed: EventDispatchService.handleHKey(). */
    static void hardKey(String name) {
        KEYS.execute(() -> {
            try {
                Object svc = eventService();
                svc.getClass().getMethod("handleHKey", String.class).invoke(svc, name);
                Agent.note("host: key", name);
            } catch (Throwable x) {
                Agent.note("host: key " + name, "failed: " + x);
            }
        });
    }

    /** A knob event: the left knob (volume: Volume_Left / _Right / _Enter) or the right
     *  knob (DDS_Left / _Right / _Enter), `steps` detents: sendHKRotaryLeft / Right(). */
    static void rotary(boolean right, String name, int steps) {
        KEYS.execute(() -> {
            try {
                Object svc = eventService();
                svc.getClass().getMethod(right ? "sendHKRotaryRight" : "sendHKRotaryLeft", String.class, int.class)
                   .invoke(svc, name, steps);
                Agent.note("host: knob", name + " x" + steps);
            } catch (Throwable x) {
                Agent.note("host: knob " + name, "failed: " + x);
            }
        });
    }

    /**
     * Hard keys: each line of the key file (fwstub.keys, default /keys.txt on the sandbox
     * drive), e.g. HK_Setup_Pressed, goes to the firmware's key entry
     * EventDispatchService.handleHKey(); the file is emptied after reading.
     */
    /** A key-file line "registry <path> <key> <value>": a string registry value written;
     *  "registry-int <path> <key> <n>": an int one (the car's side for settings with no input
     *  of their own, e.g. /system/settings DayNight Night, /RNS/app/HMI skin 2). */
    static void registry(String[] p) {
        boolean asInt = p[0].equals("registry-int");
        if (p.length < 4) { Agent.note("host: registry", "usage: " + p[0] + " <path> <key> <value>"); return; }
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Object now;
            if (asInt) {
                reg.getMethod("setRegistryValueAsInt", String.class, String.class, int.class).invoke(null, p[1], p[2], Integer.parseInt(p[3]));
                now = reg.getMethod("getRegistryValueAsInt", String.class, String.class).invoke(null, p[1], p[2]);
            } else {
                reg.getMethod("setRegistryValueAsString", String.class, String.class, String.class).invoke(null, p[1], p[2], p[3]);
                now = reg.getMethod("getRegistryValueAsString", String.class, String.class).invoke(null, p[1], p[2]);
            }
            Agent.note("host: registry", p[1] + " " + p[2] + " = " + now);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: registry " + p[2], "failed: " + c);
        }
    }

    /** A key-file line "ui-dump": every window's component tree (class, bounds in its parent,
     *  visible), written to ui-dump.txt on the sandbox drive. */
    static void uiDump() {
        StringBuilder out = new StringBuilder();
        for (java.awt.Window w : java.awt.Window.getWindows()) dumpComponent(w, 0, out);
        try {
            java.nio.file.Files.write(java.nio.file.Paths.get("/ui-dump.txt"), out.toString().getBytes("UTF-8"));
            Agent.note("host: ui-dump", out.length() + " characters to ui-dump.txt");
        } catch (Throwable t) {
            Agent.note("host: ui-dump", "failed: " + t);
        }
    }

    static void dumpComponent(java.awt.Component c, int depth, StringBuilder out) {
        java.awt.Rectangle r = c.getBounds();
        out.append("  ".repeat(depth)).append(c.getClass().getName()).append(' ')
           .append(r.x).append(',').append(r.y).append(' ').append(r.width).append('x').append(r.height)
           .append(c.isVisible() ? "" : " hidden");
        String n = c.getName();
        if (n != null) out.append(" name=").append(n);
        for (String m : new String[]{"getText", "getLabel"}) {
            try {
                Object t = c.getClass().getMethod(m).invoke(c);
                if (t instanceof String && !((String) t).isEmpty()) {
                    StringBuilder e = new StringBuilder();
                    for (char ch : ((String) t).toCharArray())
                        e.append(ch >= 32 && ch < 127 ? String.valueOf(ch) : String.format("\\u%04x", (int) ch));
                    out.append(" text=\"").append(e).append('"');
                    break;
                }
            } catch (Throwable ignored) {
            }
        }
        java.awt.Font f = c.getFont();
        if (f != null && !(c instanceof java.awt.Window)) out.append(" font=").append(f.getName()).append('/').append(f.getStyle()).append('/').append(f.getSize());
        out.append('\n');
        if (c instanceof java.awt.Container && depth < 40)
            for (java.awt.Component k : ((java.awt.Container) c).getComponents()) dumpComponent(k, depth + 1, out);
    }

    /** A key-file line "registry-dump <path>": the system registry below path (keys, values,
     *  children), written to registry-dump.txt on the sandbox drive. */
    static void registryDump(String path) {
        StringBuilder out = new StringBuilder();
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Object node = reg.getMethod("getRegistryNode", String.class).invoke(null, path);
            dumpNode(node, path, 0, out);
            java.nio.file.Files.write(java.nio.file.Paths.get("/registry-dump.txt"), out.toString().getBytes("UTF-8"));
            Agent.note("host: registry-dump " + path, out.length() + " characters to registry-dump.txt");
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: registry-dump " + path, "failed: " + c);
        }
    }

    static void dumpNode(Object node, String path, int depth, StringBuilder out) throws Exception {
        if (node == null || depth > 12) return;
        Class<?> c = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
        out.append(path).append("\n");
        String[] keys = (String[]) c.getMethod("keys").invoke(node);
        String[] children = (String[]) c.getMethod("childrenNames").invoke(node);
        for (String k : keys == null ? new String[0] : keys) {
            Object v;
            try { v = c.getMethod("getString", String.class, String.class).invoke(node, k, null); }
            catch (Throwable t) {
                try { v = c.getMethod("getInt", String.class, int.class).invoke(node, k, Integer.MIN_VALUE); }
                catch (Throwable t2) {
                    try { v = c.getMethod("getBoolean", String.class, boolean.class).invoke(node, k, false); }
                    catch (Throwable t3) {   // byte arrays (the audio curves, ...): their numbers
                        try {
                            Object b = c.getMethod("getByteArray", String.class, byte[].class).invoke(node, k, null);
                            v = b instanceof byte[] ? java.util.Arrays.toString((byte[]) b) : "?";
                        } catch (Throwable t4) { v = "?"; }
                    }
                }
            }
            if (v instanceof String && ((String) v).startsWith("[B@")) try {   // a byte array read as a string
                Object b = c.getMethod("getByteArray", String.class, byte[].class).invoke(node, k, null);
                if (b instanceof byte[]) v = java.util.Arrays.toString((byte[]) b);
            } catch (Throwable t) {
                // left as it is
            }
            out.append("  ").append(k).append(" = ").append(v).append("\n");
        }
        for (String child : children == null ? new String[0] : children)
            dumpNode(c.getMethod("getNode", String.class).invoke(node, child), path + "/" + child, depth + 1, out);
    }

    /** A key-file line "registry-remove <path> <key>": the key removed and the registry saved. */
    static void registryRemove(String[] p) {
        if (p.length < 3) { Agent.note("host: registry-remove", "usage: registry-remove <path> <key>"); return; }
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
            Object node = reg.getMethod("getRegistryNode", String.class).invoke(null, p[1]);
            rn.getMethod("remove", String.class).invoke(node, p[2]);
            rn.getMethod("flush").invoke(node);
            Agent.note("host: registry-remove", p[1] + " " + p[2]);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: registry-remove " + p[2], "failed: " + c);
        }
    }

    static void keyInput() {
        Thread t = new Thread(() -> {
            java.nio.file.Path file = java.nio.file.Paths.get(System.getProperty("fwstub.keys", "/keys.txt"));
            while (true) {
                sleep(500);
                try {
                    if (!java.nio.file.Files.exists(file)) continue;
                    List<String> lines = java.nio.file.Files.readAllLines(file);
                    if (lines.isEmpty()) continue;
                    java.nio.file.Files.write(file, new byte[0]);
                    for (String k : lines) {
                        if (k.isBlank()) continue;
                        if (k.startsWith("registry-dump ")) registryDump(k.trim().substring(14).trim());
                        else if (k.trim().equals("ui-dump")) uiDump();
                        else if (k.startsWith("menu ")) HostMenu.pick(k.trim().substring(5).trim());
                        else if (k.startsWith("service ")) {
                            String n = k.trim().substring(8).trim();
                            Object svc = null;
                            try { svc = service(n); } catch (Throwable x) { svc = x; }
                            Agent.note("host: service " + n, svc == null ? "not registered" : String.valueOf(svc.getClass().getName()));
                        }
                        else if (k.startsWith("registry-remove ")) registryRemove(k.trim().split("\\s+", 3));
                        else if (k.startsWith("registry ") || k.startsWith("registry-int ")) registry(k.trim().split("\\s+", 4));
                        else hardKey(k.trim());
                    }
                } catch (Throwable x) {
                    Agent.note("host: key input", "failed: " + x);
                }
            }
        }, "fwstub host: keys");
        t.setDaemon(true);
        t.start();
    }

    /**
     * Touches: each line "x y" of the touch file (fwstub.touch, default /touch.txt on the
     * sandbox drive) is a tap at that point of the 800x480 screen ("hold x y ms": held; "front x y [ms]": a
     * click on the bezel photo, in its pixels, held ms; "wheel x y n": n wheel steps
     * there, negative = up / clockwise): mouse pressed, released
     * and clicked posted to the screen window's event queue (AWT hands them to the widget
     * under the point, as for the unit's touch screen). The file is emptied after reading.
     */
    static void touchInput() {
        Thread t = new Thread(() -> {
            java.nio.file.Path file = java.nio.file.Paths.get(System.getProperty("fwstub.touch", "/touch.txt"));
            while (true) {
                sleep(200);
                try {
                    if (!java.nio.file.Files.exists(file)) continue;
                    List<String> lines = java.nio.file.Files.readAllLines(file);
                    if (lines.isEmpty()) continue;
                    java.nio.file.Files.write(file, new byte[0]);
                    for (String line : lines) {
                        String[] p = line.trim().split("[\\s,]+");
                        if (p.length >= 3 && (p[0].equals("front") || p[0].equals("wheel"))) {   // the bezel, photo pixels
                            int x = Integer.parseInt(p[1]), y = Integer.parseInt(p[2]);
                            if (p[0].equals("front")) Bezel.click(x, y, p.length > 3 ? Long.parseLong(p[3]) : 120, 0);
                            else Bezel.click(x, y, 0, p.length > 3 ? Integer.parseInt(p[3]) : 1);
                            sleep(300);
                            continue;
                        }
                        if (p.length >= 4 && p[0].equals("hold")) {           // "hold x y ms": a long press
                            tap(Integer.parseInt(p[1]), Integer.parseInt(p[2]), Long.parseLong(p[3]));
                            sleep(300);
                            continue;
                        }
                        if (p.length < 2) continue;
                        tap(Integer.parseInt(p[0]), Integer.parseInt(p[1]));
                        sleep(300);
                    }
                } catch (Throwable x) {
                    Agent.note("host: touch input", "failed: " + x);
                }
            }
        }, "fwstub host: touch");
        t.setDaemon(true);
        t.start();
    }

    /**
     * The unit's touch screen clicks when touched (the amplifier's beep, made by the hardware)
     * while the setting "acoustic touch screen" is on: the firmware keeps it in the registry
     * (/system/uiset BeepOnClick, read at each touch). The click: mediaserver's VW click.
     */
    static void touchClicks() {
        java.awt.Toolkit.getDefaultToolkit().addAWTEventListener(e -> {
            if (e.getID() != java.awt.event.MouseEvent.MOUSE_PRESSED) return;
            Object src = e.getSource();
            java.awt.Window w = src instanceof java.awt.Window ? (java.awt.Window) src
                              : src instanceof java.awt.Component ? javax.swing.SwingUtilities.getWindowAncestor((java.awt.Component) src) : null;
            if (w == null || w != Bezel.screen) return;
            if (beepOnClick()) Playback.send("beep chime 9 30");
        }, java.awt.AWTEvent.MOUSE_EVENT_MASK);
    }

    static boolean beepOnClick() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            Class<?> rn = Class.forName("vdo.bsl.svc.reg.RegistryNode", true, firmware);
            Object node = reg.getMethod("getRegistryNode", String.class).invoke(null, "/system/uiset");
            return node == null || (Boolean) rn.getMethod("getBoolean", String.class, boolean.class).invoke(node, "BeepOnClick", true);
        } catch (Throwable t) {
            return true;
        }
    }

    static void tap(int x, int y) { tap(x, y, 120); }

    /** A touch at (x, y) of the screen, held ms (a long press: the radio's preset store, ...). */
    static void tap(int x, int y, long ms) {
        java.awt.Window screen = null;
        for (java.awt.Window w : java.awt.Window.getWindows())
            if (w.isShowing() && w.getWidth() >= 800 && w.getHeight() >= 480) screen = w;
        if (screen == null) { Agent.note("host: touch", "no screen window"); return; }
        // the deepest heavyweight component under the point gets the events (as the
        // native window system delivers them); AWT hands them on to its widgets
        java.awt.Component at = screen.findComponentAt(x, y);
        java.awt.Component target = at;
        while (target != null && target.isLightweight()) target = target.getParent();
        if (target == null) target = screen;
        int tx = x, ty = y;
        for (java.awt.Component c = target; c != null && c != screen; c = c.getParent()) {
            tx -= c.getX();
            ty -= c.getY();
        }
        java.awt.EventQueue q = java.awt.Toolkit.getDefaultToolkit().getSystemEventQueue();
        long now = System.currentTimeMillis();
        // left button on press and release, as native events and the firmware's own taps
        // (VWAbstractButton) carry it; its button listener ignores releases without it
        @SuppressWarnings("deprecation") int b1 = java.awt.event.MouseEvent.BUTTON1, down = java.awt.event.InputEvent.BUTTON1_MASK;
        q.postEvent(new java.awt.event.MouseEvent(target, java.awt.event.MouseEvent.MOUSE_MOVED, now, 0, tx, ty, 0, false, 0));
        q.postEvent(new java.awt.event.MouseEvent(target, java.awt.event.MouseEvent.MOUSE_PRESSED, now, down, tx, ty, 1, false, b1));
        sleep(ms);
        now = System.currentTimeMillis();
        q.postEvent(new java.awt.event.MouseEvent(target, java.awt.event.MouseEvent.MOUSE_RELEASED, now, down, tx, ty, 1, false, b1));
        q.postEvent(new java.awt.event.MouseEvent(target, java.awt.event.MouseEvent.MOUSE_CLICKED, now, down, tx, ty, 1, false, b1));
        StringBuilder path = new StringBuilder();
        for (java.awt.Component c = at; c != null; c = c.getParent())
            path.append(c.getClass().getName()).append(c.isLightweight() ? "" : "[hw]").append(" < ");
        Agent.note("host: touch", x + "," + y + " on " + screen.getClass().getName() + ": " + path);
    }

    static void sleep(long ms) {
        try { Thread.sleep(ms); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
    }

    static void waitForStartup() {
        boolean seen = false;
        long end = System.currentTimeMillis() + 300_000;
        while (System.currentTimeMillis() < end) {
            boolean running = Thread.getAllStackTraces().keySet().stream().anyMatch(x -> x.getName().equals("Aggregator"));
            if (running) seen = true;
            else if (seen) return;
            try { Thread.sleep(500); } catch (InterruptedException e) { return; }
        }
    }

    /** An IPC message of type 4 carrying a TriggerEvent with the current states. */
    static Object triggerMessage(ClassLoader cl) {
        try {
            Class<?> te = Class.forName("vdo.bsl.pwr.trigger.TriggerEvent", true, cl);
            Class<?> trg = Class.forName("vdo.bsl.pwr.trigger.Trigger", true, cl);
            Object ev = te.getConstructor(Object.class, trg, String[][].class).newInstance("host", null, states);
            Class<?> msg = Class.forName("vdo.pwr.impl.svc.ipc.IPCMessage", true, cl);
            for (Constructor<?> c : msg.getDeclaredConstructors()) {
                Class<?>[] p = c.getParameterTypes();
                if (p.length == 2 && p[0] == byte.class) {
                    c.setAccessible(true);
                    return c.newInstance((byte) 4, ev);
                }
            }
            throw new IllegalStateException("no IPCMessage(byte, event) constructor");
        } catch (Exception e) {
            Agent.note("host: trigger message", "failed: " + e);
            return null;
        }
    }

    static Object take(BlockingQueue<?> q) {
        while (true) {
            try { return q.take(); } catch (InterruptedException e) { /* a native call does not see interrupts */ }
        }
    }

    /** The unit's system memory as its memory monitor reads it (HeapInfo): 128 MB, half free. */
    static final long SYSTEM_MEMORY = 128L << 20, SYSTEM_MEMORY_FREE = 64L << 20;

    /**
     * SystemMemory.getSysPartInfo: the system partition's statistics, which the native code
     * writes into the object's fields. The memory monitor (RNSMemoryMonitor) compares the
     * largest free block with 2.5 MB (9 MB during a language change); at 0 it reads "very low
     * memory" at every cycle and, where the build allows it, forces compactions.
     */
    static void systemMemory(Object sm) {
        try {
            Class<?> c = sm.getClass();
            c.getField("numBytesFree").setLong(sm, SYSTEM_MEMORY_FREE);
            c.getField("maxBlockSizeFree").setLong(sm, 32L << 20);
            c.getField("numBlocksFree").setLong(sm, 64);
            c.getField("numBytesAlloc").setLong(sm, SYSTEM_MEMORY - SYSTEM_MEMORY_FREE);
            c.getField("numBlocksAlloc").setLong(sm, 50000);
        } catch (ReflectiveOperationException e) {
            Agent.note("host: system memory", "failed: " + e);
        }
    }

    /**
     * The firmware's logger hands its messages to the unit's native logger, which isn't here:
     * those with an exception (a stack trace among the texts, e.g. the thread pool's
     * "EXCEPTION IN THREAD POOL") are printed, so failures don't go unseen.
     */
    static void nativeLog(Object[] a) {
        boolean stack = false;
        for (int i = 3; i < a.length; i++) stack |= a[i] instanceof String && ((String) a[i]).contains("\tat ");
        if (!stack) return;
        StringBuilder b = new StringBuilder("[native log ").append(a[2]).append(']');
        for (int i = 3; i < a.length; i++) b.append(' ').append(a[i]);
        System.err.println(b);
    }

    /** Bridge key of the firmware's getLocationOnScreen() calls (rewritten by the agent). */
    static final String SCREEN_LOCATION = "fwstub.locationOnScreen";

    /** A component's location in its window: on the unit the HMI's window is the display. */
    static java.awt.Point screenLocation(java.awt.Component c) {
        if (!c.isShowing()) return c.getLocationOnScreen();   // the same exception as on the unit
        java.awt.Point p = new java.awt.Point();
        for (java.awt.Component k = c; k != null && !(k instanceof java.awt.Window); k = k.getParent()) {
            p.x += k.getX();
            p.y += k.getY();
        }
        return p;
    }

    @Override
    public Object apply(Object[] a) {
        String key = (String) a[0];
        Object self = a[1];
        if (firmware == null && self != null) firmware = self.getClass().getClassLoader();
        switch (key) {
            case SCREEN_LOCATION:
                return screenLocation((java.awt.Component) a[1]);
            case "vdo.bsl.impl.svc.clog.NativeLoggerProxy.nativeLog(ILjava/lang/String;)V":
            case "vdo.bsl.impl.svc.clog.NativeLoggerProxy.nativeLog(ILjava/lang/String;Ljava/lang/String;)V":
            case "vdo.bsl.impl.svc.clog.NativeLoggerProxy.nativeLog(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V":
                nativeLog(a);
                return null;
            case "vdo.tools.aggregator.runtime.plugins.SystemMemory.getSysPartInfo()V":
                systemMemory(a[1]);
                return null;
            case "com.insignia.vm.HeapInfo.getTotalSystemMemory()J":
                return SYSTEM_MEMORY;
            case "com.insignia.vm.HeapInfo.getFreeSystemMemory()J":
                return SYSTEM_MEMORY_FREE;
            case "vdo.svc.media.dirscan.ContainerReader.readDir(Ljava/lang/String;)[B":
                return Media.readDir((String) a[2]);
            case "vdo.svc.media.dirscan.Directory.open(Ljava/lang/String;)I":
                return Media.dirOpen((String) a[2]);
            case "vdo.svc.media.dirscan.Directory.read(ILjava/lang/String;)[B":
                return Media.dirRead((Integer) a[2]);
            case "vdo.svc.media.dirscan.Directory.rewind(I)V":
                Media.dirRewind((Integer) a[2]);
                return null;
            case "vdo.svc.media.dirscan.Directory.close(I)V":
                Media.dirClose((Integer) a[2]);
                return null;
            case "vdo.most.impl.net.NetWrapper.SendMsgToNative(ISSSSI[B)Z":
                return Most.send((Integer) a[2], (Short) a[3], (Short) a[4], (Short) a[5], (Short) a[6], (byte[]) a[8]);
            case "vdo.sf.diag.configadaptor.EcuDataServiceImpl.setRegistryData(I[BIBB)I":
                return Nvr.set((Integer) a[2], (byte[]) a[3], (Integer) a[4]);
            case "vdo.sf.diag.configadaptor.EcuDataServiceImpl.getRegistryData(III)[B":
                return Nvr.get((Integer) a[2], (Integer) a[3], (Integer) a[4]);
            case "vdo.sf.diag.configadaptor.EcuDataServiceImpl.getItemSize(II)I":
                return Nvr.size((Integer) a[2], (Integer) a[3]);
            case "vdo.sf.diag.configadaptor.EcuDataServiceImpl.deleteRegistryItem(II)Z":
                return Nvr.delete((Integer) a[2], (Integer) a[3]);
            case "vdo.pwr.wrp.PowerWrapperImpl.getPwrMsg()I":
                return take(PWR);
            case "vdo.pwr.wrp.PowerWrapperImpl.getStatesFromNative()[[Ljava/lang/String;":
                return states;
            case "vdo.pwr.impl.svc.ipc.IPCMessageDispatcher.getIPCMessage()Lvdo/pwr/impl/svc/ipc/IPCMessage;": {
                @SuppressWarnings("unchecked")
                Function<ClassLoader, Object> b = (Function<ClassLoader, Object>) take(IPC);
                Object m = b.apply(self.getClass().getClassLoader());
                Agent.note("host: IPC message delivered", String.valueOf(m));
                return m;
            }
            default:
                Object r = Playback.apply(key, a);   // the file players and their event queue
                if (r != Playback.NONE) return r;
                r = Traffic.apply(key, a);           // the traffic library
                if (r != Playback.NONE) return r;
                Agent.note("host: no handler for " + key, "returning null");
                return null;
        }
    }
}
