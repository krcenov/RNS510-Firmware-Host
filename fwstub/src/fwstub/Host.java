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
            Agent.note("host: start sequence over", "sending suspend, run-up and power modes");
            PWR.add(0);                               // from suspend ...
            sleep(3000);
            PWR.add(2);                               // ... to run-up (full power: the devices go to D0)
            sleep(3000);
            initialContext();                         // the context showing when the unit was switched off
            lifecycleRunUp();                         // the native lifecycle manager: services to D0
            allContextsAvailable();                   // ... and at the end of run-up: every context may show
            initialContext();
            sleep(2000);
            javaAnimations();                         // widget animations played by the firmware's Java player
            carUnits();                               // the car's units: km, degrees Celsius
            normalRunDown();                          // the unit was switched off normally last time
                                                      // (read when the HMI turns on; the user registry is up now)
            IPC.add(Host::triggerMessage);
            keyInput();                               // hard keys from the key file
            touchInput();                             // touches from the touch file
            Bezel.show();                             // the unit's front: the screen in the bezel photo, its buttons and knobs
        }, "fwstub host: car");
        t.setDaemon(true);
        t.start();
    }

    /** The firmware's class loader (the caller of the first native the host serves). */
    static volatile ClassLoader firmware;

    /**
     * What the unit's native lifecycle manager does at run-up through JLAX:
     * vdo.fwa.impl.jlax.LAXAdaptor.performAction(receptor id, 2 = run-up/D0, params)
     * for every service in BootConfig/JLAXServiceMapping.properties (numeric order);
     * as an extended power service (params {1}) if it is one, else as a plain one.
     */
    static void lifecycleRunUp() {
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
            for (Map.Entry<Integer, String> e : ids.entrySet()) {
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
            Agent.note("host: lifecycle run-up", ok + " of " + ids.size() + " services to D0, " + waiting + " still running");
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

    /** The car's display units (registry /system/settings, read by the unit application;
     *  unset it falls back to miles): km and degrees Celsius. */
    static void carUnits() {
        try {
            Class<?> reg = Class.forName("vdo.uis.avt.RegistryHandler", true, firmware);
            java.lang.reflect.Method set = reg.getMethod("setRegistryValueAsString", String.class, String.class, String.class);
            set.invoke(null, "system/settings", "DistanceUnit", "km");
            set.invoke(null, "system/settings", "TemperatureUnit", "C");
            Agent.note("host: registry", "DistanceUnit = km, TemperatureUnit = C");
        } catch (Throwable t) {
            Agent.note("host: registry units", "failed: " + t);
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
        if (eventService == null) {
            Class<?> lax = Class.forName("vdo.fwa.impl.jlax.LAXAdaptor", true, firmware);
            java.lang.reflect.Method gbc = lax.getDeclaredMethod("getBundleContext");
            gbc.setAccessible(true);
            Object ctx = gbc.invoke(null);
            Class<?> bc = Class.forName("org.osgi.framework.BundleContext", true, firmware);
            Object ref = bc.getMethod("getServiceReference", String.class).invoke(ctx, "vdo.rns.uii.eventdisp.EventDispatchService");
            if (ref == null) return null;
            eventService = bc.getMethod("getService", Class.forName("org.osgi.framework.ServiceReference", true, firmware)).invoke(ctx, ref);
        }
        return eventService;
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
                        if (k.startsWith("registry ") || k.startsWith("registry-int ")) registry(k.trim().split("\\s+", 4));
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
     * sandbox drive) is a tap at that point of the 800x480 screen ("front x y [ms]": a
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

    static void tap(int x, int y) {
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
        sleep(120);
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

    @Override
    public Object apply(Object[] a) {
        String key = (String) a[0];
        Object self = a[1];
        if (firmware == null && self != null) firmware = self.getClass().getClassLoader();
        switch (key) {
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
                Agent.note("host: no handler for " + key, "returning null");
                return null;
        }
    }
}
