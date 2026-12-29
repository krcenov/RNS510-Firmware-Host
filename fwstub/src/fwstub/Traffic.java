// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Traffic messages (TMC). On the unit the radio's TMC data (or DAB's) goes to a native traffic
 * library: its decoder (vdo.nav.tri.tis.tmc.TMCDecoder), the location tables (TableManager), the
 * message database (vdo.nav.tri.tis.db.std.DatabaseAccess, which tells the firmware of new,
 * changed and removed messages and fills in their details on request) and the texts the screens
 * show (vdo.nav.tri.tms.vw.VWTextGenerator). The host stands in for that library.
 *
 * The PC has no tuner yet (an SDR later), so the messages are simulated: navserver places them on
 * the roads ahead on the guided route (its traffic query, 127.0.0.1:4730) -- stationary and
 * queuing traffic, an accident, roadworks, with the road's name and the towns around it. They
 * come while the menu's Car / Traffic messages is on.
 */
final class Traffic {
    private Traffic() {}

    static final int NAV_PORT = 4730;

    static final class Msg {
        int id, version = 1, event, category, lengthM;
        double lat, lon;
        String road, from, to;
        boolean same(Msg o) {
            return event == o.event && lengthM == o.lengthM && road.equals(o.road) && from.equals(o.from) && to.equals(o.to);
        }
    }

    static final Map<Integer, Msg> MESSAGES = new LinkedHashMap<>();
    static volatile Object listener;     // the database's listener (DatabaseAccess itself)
    static volatile boolean on = "yes".equals(HostMenu.SETTINGS.getProperty("traffic"));
    static Thread feeder;

    /** The natives of the traffic library the host implements (Playback.NONE: not one of them). */
    static Object apply(String key, Object[] a) {
        switch (key) {
            case "vdo.nav.tri.tis.tmc.TMCDecoder.initFM(Ljava/lang/Class;Lvdo/nav/tri/tic/TMSListener;)V":
                tmsReady(a[3]);
                return null;
            case "vdo.nav.tri.tis.tmc.TableManager.getSupportedLanguages(Ljava/util/List;)Ljava/util/List;": {
                @SuppressWarnings("unchecked") List<Object> l = a[2] instanceof List ? (List<Object>) a[2] : new ArrayList<>();
                l.add(java.util.Locale.GERMAN);
                l.add(java.util.Locale.ENGLISH);
                return l;
            }
            case "vdo.nav.tri.tis.tmc.TableManager.getLanguage()Ljava/util/Locale;":
                return german() ? java.util.Locale.GERMAN : java.util.Locale.ENGLISH;
            case "vdo.nav.tri.tis.db.std.DatabaseAccess.setListener(Lvdo/nav/tri/tis/db/TrafficMessageDatabaseListener;)V":
                listener = a[2];
                start();
                return null;
            case "vdo.nav.tri.tis.db.std.DatabaseAccess.getAllTrafficMessages()V":
                all();
                return null;
            case "vdo.nav.tri.tis.db.std.DatabaseAccess.getTrafficMessageDetails(IILvdo/nav/tri/tis/db/TrafficMessageDetails;Lvdo/nav/tri/tis/db/TrafficMessageDetailsFactory;)Lvdo/nav/tri/tis/db/TrafficMessageDetails;":
                return details((Integer) a[2], a[4], a[5]);
            case "vdo.nav.tri.tis.db.std.DatabaseAccess.clearDDB()V":
                synchronized (MESSAGES) { MESSAGES.clear(); }
                return null;
            case "vdo.nav.tri.tms.vw.VWTextGenerator.generateShortMsgText(Lvdo/nav/tri/tms/TrafficMessage;)Lvdo/nav/tri/tms/TIText;":
                return text(a[2], false, false);
            case "vdo.nav.tri.tms.vw.VWTextGenerator.generateLongMsgText(Lvdo/nav/tri/tms/TrafficMessage;)Lvdo/nav/tri/tms/TIText;":
                return text(a[2], true, false);
            case "vdo.nav.tri.tms.vw.VWTextGenerator.generateShortLocationText(Lvdo/nav/tri/tms/TrafficMessage;)Lvdo/nav/tri/tms/TIText;":
                return text(a[2], false, true);
            case "vdo.nav.tri.tms.vw.VWTextGenerator.generateLongLocationText(Lvdo/nav/tri/tms/TrafficMessage;)Lvdo/nav/tri/tms/TIText;":
                return text(a[2], true, true);
            case "vdo.nav.tri.tic.std.CATMCDecoder.decryptLocationCode(II)I":
                return a[2];   // no encrypted services: the location code as it is
            default:
                return Playback.NONE;
        }
    }

    static boolean german() {
        String l = HostMenu.SETTINGS.getProperty("language");
        return l == null || l.equals("de");
    }

    /** The decoder is up: its listener told so (TMSListener.tmsReady). */
    static void tmsReady(Object tms) {
        if (tms == null) return;
        Thread t = new Thread(() -> {
            try {
                Class<?> c = Class.forName("vdo.nav.tri.tic.TMSListener", true, Host.firmware);
                c.getMethod("tmsReady").invoke(tms);
            } catch (Throwable x) {
                Agent.note("host: traffic", "tmsReady failed: " + x);
            }
        }, "fwstub host: traffic ready");
        t.setDaemon(true);
        t.start();
    }

    // ---- the database

    static void notifyChange(int reason, int id, int version) {
        Object l = listener;
        if (l == null) return;
        try {
            Class<?> lc = Class.forName("vdo.nav.tri.tis.db.TrafficMessageDatabaseListener", true, Host.firmware);
            Class<?> rc = Class.forName("vdo.nav.tri.tis.db.TrafficMessageDatabaseListener$DatabaseChangeReason", true, Host.firmware);
            Object r = rc.getMethod("lookUp", int.class).invoke(null, reason);
            lc.getMethod("databaseChanged", rc, int.class, int.class).invoke(l, r, id, version);
        } catch (Throwable x) {
            Throwable c = x instanceof java.lang.reflect.InvocationTargetException ? x.getCause() : x;
            Agent.note("host: traffic", "notification failed: " + c);
        }
    }

    static final int UPDATE = 1, REMOVE = 2, END_FLAG = 4;

    static void all() {
        List<Msg> list;
        synchronized (MESSAGES) { list = new ArrayList<>(MESSAGES.values()); }
        for (Msg m : list) notifyChange(UPDATE, m.id, m.version);
        notifyChange(END_FLAG, 0, 0);
    }

    /** A message's details, filled into the firmware's details object. */
    static Object details(int id, Object d, Object factory) {
        Msg m;
        synchronized (MESSAGES) { m = MESSAGES.get(id); }
        if (m == null || d == null) return null;
        try {
            ClassLoader fw = Host.firmware;
            Class<?> det = Class.forName("vdo.nav.tri.tis.db.TrafficMessageDetails", true, fw);
            Class<?> fac = Class.forName("vdo.nav.tri.tis.db.TrafficMessageDetailsFactory", true, fw);
            Class<?> type = Class.forName("vdo.nav.tri.tms.TrafficMessage$TmMessageType", true, fw);
            Class<?> urg = Class.forName("vdo.nav.tri.tms.TIUrgency", true, fw);
            Class<?> cat = Class.forName("vdo.nav.tri.tms.TmLocationDetailsTmc$TmLocationCategory", true, fw);
            Class<?> coord = Class.forName("vdo.nav.tri.tms.TICoordinate", true, fw);
            Object here = coord.getConstructor(int.class, int.class).newInstance((int) Math.round(m.lon * 1e5), (int) Math.round(m.lat * 1e5));
            call(det, d, "setMessageType", type, type.getField("TMC").get(null));
            List<Object> events = new ArrayList<>();
            events.add(fac.getMethod("createTMCEventDescription", short.class, short.class, int.class).invoke(factory, (short) m.event, (short) 0, 0));
            call(det, d, "setTmcEventList", List.class, events);
            call(det, d, "setCategory", int.class, m.category);
            call(det, d, "setProvidedLength", int.class, m.lengthM);
            call(det, d, "setEstimatedLength", int.class, m.lengthM);
            call(det, d, "setUrgency", urg, urg.getField("NORMAL").get(null));
            call(det, d, "setFlow", boolean.class, false);
            call(det, d, "setIsBidirectional", boolean.class, false);
            call(det, d, "setTailCoordinate", coord, here);
            call(det, d, "setLocationCode", int.class, m.id);
            call(det, d, "setExtent", short.class, (short) 1);
            call(det, d, "setLocationCategory", cat, cat.getField("POINT").get(null));
            call(det, d, "setPositiveDirection", boolean.class, true);
            List<Object> locations = new ArrayList<>();
            locations.add(fac.getMethod("createTMCLocation", int.class, coord, int.class, int.class).invoke(factory, m.id, here, 1, 1));
            call(det, d, "setLocationCodeList", List.class, locations);
            call(det, d, "setServiceProviderName", String.class, "RNS510 Host");
            call(det, d, "setProgramService", String.class, "SIMUL");
            det.getMethod("setLocationText", String.class, String.class, String.class, String.class, String.class, String.class)
               .invoke(d, "", m.road, m.from, m.to, m.from, m.to);
            long now = System.currentTimeMillis() / 1000;   // seconds
            call(det, d, "setReceptionTime", long.class, now);
            call(det, d, "setStartTime", long.class, now);
            call(det, d, "setEndTime", long.class, 0L);
            return d;
        } catch (Throwable x) {
            Throwable c = x instanceof java.lang.reflect.InvocationTargetException ? x.getCause() : x;
            Agent.note("host: traffic", "details of " + id + " failed: " + c);
            return null;
        }
    }

    static void call(Class<?> c, Object o, String name, Class<?> type, Object value) throws Exception {
        Method m = c.getMethod(name, type);
        m.invoke(o, value);
    }

    // ---- the texts

    static final Map<Integer, String[]> EVENTS = Map.of(   // ALERT-C event: German, English
        101, new String[]{"Stau", "Stationary traffic"},
        108, new String[]{"stockender Verkehr", "Queuing traffic"},
        201, new String[]{"Unfall", "Accident"},
        701, new String[]{"Baustelle", "Roadworks"});

    static Object text(Object message, boolean lng, boolean location) {
        Msg m = null;
        try {
            int id = (Integer) message.getClass().getMethod("id").invoke(message);
            synchronized (MESSAGES) { m = MESSAGES.get(id); }
        } catch (Throwable ignored) {
        }
        String[] lines;
        boolean de = german();
        if (m == null) {
            lines = new String[]{""};
        } else if (location) {
            String road = m.road.isEmpty() ? (de ? "Straße" : "Road") : m.road;
            lines = lng ? new String[]{road, m.from + " - " + m.to, ""} : new String[]{road};   // the details show three lines
        } else {
            String[] e = EVENTS.getOrDefault(m.event, new String[]{"Verkehrsmeldung", "Traffic message"});
            String what = de ? e[0] : e[1];
            String km = String.format(java.util.Locale.ROOT, "%.1f km", m.lengthM / 1000.0);
            lines = lng ? new String[]{what + ", " + km} : new String[]{what};
        }
        try {
            return Class.forName("vdo.nav.tri.tms.vw.TITextImpl", true, Host.firmware).getConstructor(String[].class).newInstance((Object) lines);
        } catch (Throwable x) {
            return null;
        }
    }

    // ---- the feed: navserver's simulated messages while traffic is on

    static synchronized void start() {
        if (feeder != null) return;
        feeder = new Thread(() -> {
            while (true) {
                try {
                    update(on ? query() : new ArrayList<>());
                } catch (Throwable x) {
                    Agent.note("host: traffic", "update failed: " + x);
                }
                Host.sleep(15000);
            }
        }, "fwstub host: traffic");
        feeder.setDaemon(true);
        feeder.start();
    }

    static void setOn(boolean value) {
        on = value;
        Thread t = new Thread(() -> update(value ? query() : new ArrayList<>()), "fwstub host: traffic switch");
        t.setDaemon(true);
        t.start();
    }

    static List<Msg> query() {
        List<Msg> out = new ArrayList<>();
        try (Socket s = new Socket("127.0.0.1", NAV_PORT)) {
            s.setSoTimeout(5000);
            OutputStream o = s.getOutputStream();
            o.write("traffic\n".getBytes(StandardCharsets.UTF_8));
            o.flush();
            BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
            for (String line; (line = in.readLine()) != null && !line.equals("end"); ) {
                String[] f = line.split("\\|", -1);
                if (f.length < 9) continue;
                Msg m = new Msg();
                m.id = Integer.parseInt(f[0]);
                m.event = Integer.parseInt(f[1]);
                m.category = Integer.parseInt(f[2]);
                m.lat = Double.parseDouble(f[3]);
                m.lon = Double.parseDouble(f[4]);
                m.lengthM = Integer.parseInt(f[5]);
                m.road = f[6];
                m.from = f[7];
                m.to = f[8];
                out.add(m);
            }
        } catch (Exception e) {
            // navserver not up yet: no messages this time
        }
        return out;
    }

    /** The database brought to the messages given: new and changed ones announced, gone ones removed. */
    static synchronized void update(List<Msg> now) {
        List<int[]> changes = new ArrayList<>();
        synchronized (MESSAGES) {
            Map<Integer, Msg> next = new LinkedHashMap<>();
            for (Msg m : now) {
                Msg old = MESSAGES.get(m.id);
                if (old != null) m.version = old.same(m) ? old.version : old.version + 1;
                next.put(m.id, m);
                if (old == null || !old.same(m)) changes.add(new int[]{UPDATE, m.id, m.version});
            }
            for (Msg old : MESSAGES.values())
                if (!next.containsKey(old.id)) changes.add(new int[]{REMOVE, old.id, old.version});
            MESSAGES.clear();
            MESSAGES.putAll(next);
        }
        for (int[] c : changes) notifyChange(c[0], c[1], c[2]);
        if (!changes.isEmpty()) {
            notifyChange(END_FLAG, 0, 0);
            Agent.note("host: traffic", MESSAGES.size() + " messages (" + changes.size() + " changes)");
        }
    }
}
