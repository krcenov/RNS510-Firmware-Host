// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.Hashtable;

/**
 * The unit's removable media: the SD card and the disc drive. On the unit a card is mounted at /sda and the
 * native media layer tells the media admin (vdo.svc.media.MediaAdminImpl, through
 * fromNative_newMediaData) a medium arrived: drive Internal.Drive.SD, content "file",
 * mount point /sda. The media admin then reads its folders (ContainerReader's native
 * readDir) and the navigation (destinations, personal POIs, travel guides under /sda) and
 * the media player see it.
 *
 * Here a folder of the user's stands for the card: the sandbox's /sda becomes a directory
 * junction to it, and the host announces the medium as the native side does; eject
 * announces its removal and removes the junction (the folder itself stays as it is).
 *
 * The disc drive likewise at /cddos (drive Internal.Drive.DVD): a folder as a data disc
 * (MP3 and the like), or "empty". The drive's state must be known: the source manager
 * waits for the analysis of every drive (hard disk, SD, DVD) before the media screens
 * leave "System wird gestartet" (Overlay_PO_SYS_MEDIA_INIT); a unit's empty drive reports
 * an empty medium, as the host does without a disc.
 */
final class Media {
    private Media() {}

    static final String SD_MOUNT = "/sda", DISC_MOUNT = "/cddos";
    static volatile Object sdMedium;   // the MediaData announced for the card (or the empty slot)
    static volatile boolean sdCard;    // sdMedium is a card
    static volatile Object discMedium; // for the drive (a disc, or the empty drive)

    static Path sandboxPath(String unitPath) {
        String root = System.getProperty("fwstub.sandbox", "R:\\");
        return Paths.get(root, unitPath.substring(1));
    }

    /**
     * ContainerReader.readDir(path): the entries of a folder for the media admin's scan, one
     * per entry: 'U' (folder) or 'V' (file), the name's UTF-8 length (2 bytes, big-endian), the
     * name. Folders and files in name order; the firmware sorts them again.
     */
    static byte[] readDir(String path) {
        File dir = new File(path);
        String[] names = dir.list();
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        if (names == null) return out.toByteArray();
        Arrays.sort(names, String.CASE_INSENSITIVE_ORDER);
        for (String n : names) {
            byte[] b = n.getBytes(StandardCharsets.UTF_8);
            if (b.length == 0 || b.length > 0xFFFF) continue;
            out.write(new File(dir, n).isDirectory() ? 'U' : 'V');
            out.write(b.length >> 8);
            out.write(b.length & 0xFF);
            out.write(b, 0, b.length);
        }
        return out.toByteArray();
    }

    /** Open folder listings of Directory (handle -> entries and the next one to read). */
    private static final java.util.Map<Integer, Object[]> DIRS = new java.util.HashMap<>();
    private static int nextDir = 1;

    /**
     * vdo.svc.media.dirscan.Directory.open(path): a handle (0 = no such folder) for the media
     * admin's content scan, which walks a medium entry by entry with read(handle, path).
     */
    static synchronized int dirOpen(String path) {
        String[] names = new File(path).list();
        if (names == null) return 0;
        Arrays.sort(names, String.CASE_INSENSITIVE_ORDER);
        int h = nextDir++;
        if (nextDir == Integer.MAX_VALUE) nextDir = 1;
        DIRS.put(h, new Object[]{path, names, 0});
        return h;
    }

    /** Directory.read(handle, path): the next entry, byte 0 = 1 for a folder, then the name in
     *  UTF-8; null after the last. */
    static synchronized byte[] dirRead(int h) {
        Object[] d = DIRS.get(h);
        if (d == null) return null;
        String[] names = (String[]) d[1];
        int i = (Integer) d[2];
        if (i >= names.length) return null;
        d[2] = i + 1;
        byte[] n = names[i].getBytes(StandardCharsets.UTF_8);
        byte[] r = new byte[n.length + 1];
        r[0] = (byte) (new File((String) d[0], names[i]).isDirectory() ? 1 : 0);
        System.arraycopy(n, 0, r, 1, n.length);
        return r;
    }

    static synchronized void dirRewind(int h) {
        Object[] d = DIRS.get(h);
        if (d != null) d[2] = 0;
    }

    static synchronized void dirClose(int h) {
        DIRS.remove(h);
    }

    static final String HD_MOUNT = "/hdb1";

    /**
     * The unit's hard disk: its music partition (the jukebox) at /hdb1, a folder of the
     * sandbox (the unit's own, kept between runs). Announced as the native media layer does
     * at start (drive Internal.Drive.HD) and reported to its drive admin with its volume.
     */
    static synchronized void hardDisk() {
        try {
            Path dir = sandboxPath(HD_MOUNT);
            Files.createDirectories(dir);
            admin("newMediaData", medium("Internal.Drive.HD", HD_MOUNT, "", "file"));
            driveStatus("Internal.Drive.HD", HD_MOUNT, dir.toFile(), STATUS_OK);
            Agent.note("host: hard disk", HD_MOUNT + " = " + dir);
        } catch (Throwable t) {
            Agent.note("host: hard disk", "failed: " + t);
        }
    }

    /** The card: the folder linked at /sda and announced; an earlier card is ejected first. */
    static synchronized void insertSd(String folder) {
        removeSd();
        Path link = sandboxPath(SD_MOUNT);
        try {
            if (Files.isDirectory(link, java.nio.file.LinkOption.NOFOLLOW_LINKS) && !isJunction(link)) {
                try (java.util.stream.Stream<Path> s = Files.list(link)) {
                    if (s.findAny().isEmpty()) Files.delete(link);   // the empty slot's folder
                }
            }
            if (Files.exists(link, java.nio.file.LinkOption.NOFOLLOW_LINKS) && !unlink(link)) {
                Agent.note("host: SD card", link + " is in the way (not a link the host made)");
                return;
            }
            if (!run("cmd", "/c", "mklink", "/J", link.toString(), folder)) {
                Agent.note("host: SD card", "cannot link " + link + " to " + folder);
                return;
            }
            Object medium = medium("Internal.Drive.SD", SD_MOUNT, new File(folder).getName(), "file");
            admin("newMediaData", medium);
            sdMedium = medium;
            sdCard = true;
            // as a card goes in: no medium, inserting, then the card and its volume
            for (short s : new short[]{MEDIA_OUT, MEDIA_INSERTING}) driveStatus("Internal.Drive.SD", SD_MOUNT, null, s);
            driveStatus("Internal.Drive.SD", SD_MOUNT, new File(folder), STATUS_OK);
            Agent.note("host: SD card", "inserted: " + folder);
        } catch (Throwable t) {
            Agent.note("host: SD card", "failed: " + t);
        }
    }

    /** The card out, and the slot reported empty. */
    static synchronized void ejectSd() {
        removeSd();
        emptySd();
    }

    /** The card's (or the empty slot's) medium withdrawn and the card's link removed. */
    private static void removeSd() {
        Object medium = sdMedium;
        boolean card = sdCard;
        sdMedium = null;
        sdCard = false;
        try {
            if (medium != null) {
                admin("mediaDataDeallocated", medium);
                if (card) for (short s : new short[]{MEDIA_EJECTING, MEDIA_OUT}) driveStatus("Internal.Drive.SD", SD_MOUNT, null, s);
            }
        } catch (Throwable t) {
            Agent.note("host: SD card", "eject failed: " + t);
        }
        Path link = sandboxPath(SD_MOUNT);
        if (isJunction(link)) unlink(link);
        if (card) Agent.note("host: SD card", "ejected");
    }

    /**
     * The empty slot, as the unit's SD drive reports it: no medium, and an empty medium announced
     * (as the empty DVD drive). The source manager waits for every drive of its sources (the MP3
     * source: DVD, SD, hard disk) before the media screens leave "System starting".
     */
    static synchronized void emptySd() {
        if (sdMedium != null) return;
        try {
            Files.createDirectories(sandboxPath(SD_MOUNT));
            Object medium = medium("Internal.Drive.SD", SD_MOUNT, "", "empty");
            admin("newMediaData", medium);
            sdMedium = medium;
            driveStatus("Internal.Drive.SD", SD_MOUNT, null, MEDIA_OUT);
            Agent.note("host: SD card", "slot empty");
        } catch (Throwable t) {
            Agent.note("host: SD card", "empty slot failed: " + t);
        }
    }

    /**
     * The drive's state as the unit's mass storage drive (an MOST function block) reports it to
     * its drive admin (vdo.svc.mm.da.msd.MsdAdmin, service DriveAdmin, drive.admin.device =
     * the drive), as vdo.svc.mm.da.msd.Listener.driveStatusStatus passes it on: drive state,
     * loader, locks and the volumes. The file manager (vdo.svc.fm DriveMonitor) registers a
     * volume service for each volume it hears of, which the MP3 source waits for; the source
     * manager's autoplay starts a card's music on the loader's way through "loading". With a
     * folder: one FAT32 read-write volume named after the mount point (/sda); else none.
     */
    static final short STATUS_OK = 1, MEDIA_OUT = 5, MEDIA_EJECTING = 6, MEDIA_INSERTING = 7;

    static void driveStatus(String drive, String mount, File folder, short status) {
        try {
            Object admin = null;
            Class<?> da = Class.forName("vdo.svc.driveadmin.DriveAdmin", true, Host.firmware);
            Class<?> lax = Class.forName("vdo.fwa.impl.jlax.LAXAdaptor", true, Host.firmware);
            java.lang.reflect.Method gbc = lax.getDeclaredMethod("getBundleContext");
            gbc.setAccessible(true);
            Object ctx = gbc.invoke(null);
            Class<?> bc = Class.forName("org.osgi.framework.BundleContext", true, Host.firmware);
            Object[] refs = (Object[]) bc.getMethod("getServiceReferences", String.class, String.class)
                                         .invoke(ctx, da.getName(), "(drive.admin.device=" + drive + ")");
            if (refs != null && refs.length > 0)
                admin = bc.getMethod("getService", Class.forName("org.osgi.framework.ServiceReference", true, Host.firmware))
                          .invoke(ctx, refs[0]);
            if (admin == null) { Agent.note("host: drive " + drive, "no drive admin"); return; }
            Class<?> info = Class.forName("vdo.p2.most.smsdcontrol.DriveStatusInfo", true, Host.firmware);
            Object vols;
            if (folder != null) {
                long total = folder.getTotalSpace(), free = folder.getUsableSpace();
                Object v = info.getConstructor(String.class, String.class, short.class, short.class, short.class,
                                               int.class, int.class, int.class, int.class, short.class)
                               .newInstance(mount, folder.getName(),
                                            (short) 1,                 // MSD_VOL_STATUS_OK
                                            (short) 2,                 // MSD_FILESYSTEMTYPE_FAT32
                                            (short) 2,                 // MSD_ReadWrite_Access
                                            (int) (total >>> 32), (int) total, (int) (free >>> 32), (int) free,
                                            (short) 1);                // MSD_PARTITIONTYPE_PRIMARY
                vols = java.lang.reflect.Array.newInstance(info, 1);
                java.lang.reflect.Array.set(vols, 0, v);
            } else {
                vols = java.lang.reflect.Array.newInstance(info, 0);
            }
            final Object msd = admin;
            java.util.function.Function<String, Object> field = n -> {
                try {
                    java.lang.reflect.Field f = msd.getClass().getDeclaredField(n);
                    f.setAccessible(true);
                    return f.get(msd);
                } catch (Exception e) { throw new RuntimeException(e); }
            };
            Object state = field.apply("m_driveStateImpl"), loader = field.apply("m_loaderImpl"),
                   lock = field.apply("m_lockImpl"), volumes = field.apply("m_volumeAdminImpl");
            call(state, "driveStatus", new Class<?>[]{short.class, long.class}, status, 0L);
            call(loader, "driveStatus", new Class<?>[]{short.class}, status);
            call(lock, "volumeStatus", new Class<?>[]{vols.getClass()}, vols);
            call(volumes, "volumeStatus", new Class<?>[]{vols.getClass()}, vols);
            Agent.note("host: drive " + drive, "status " + status + (folder != null ? ", volume " + mount : ""));
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: drive " + drive, "status failed: " + c);
        }
    }

    /** A method of a firmware object whose class isn't public. */
    static Object call(Object o, String name, Class<?>[] types, Object... args) throws Exception {
        java.lang.reflect.Method m = o.getClass().getMethod(name, types);
        m.setAccessible(true);
        return m.invoke(o, args);
    }

    /** The video DVD in the drive (an ISO file, a drive root or a folder), for the DVD
     *  player device (fwstub.Most, mediaserver); null if none. */
    static volatile String dvd;

    /** A video DVD: VIDEO_TS/VIDEO_TS.IFO in a folder or drive root, or that name in an
     *  ISO image's directory (ISO 9660 / UDF bridge: the first 4 MB hold the directories). */
    static boolean isVideoDvd(String path) {
        File f = new File(path);
        if (f.isDirectory()) return new File(f, "VIDEO_TS/VIDEO_TS.IFO").isFile();
        if (!f.isFile()) return false;
        try (java.io.InputStream in = new java.io.FileInputStream(f)) {
            byte[] b = in.readNBytes(4 << 20);
            return new String(b, StandardCharsets.ISO_8859_1).contains("VIDEO_TS.IFO");
        } catch (Exception e) {
            return false;
        }
    }

    /**
     * The drive's events, as the unit's drive firmware reports them to
     * vdo.e60.drivesupport.cddvd.DriveJNIWrapper.eventReceived(drive, event, value, param,
     * previous): drive 1 = DVD; events 1 loader (0 no medium, 1 inserting, 4 medium in),
     * 2 player (1 analysing, 5 stop), 8 medium type (0 unknown, 2 data, 3 CD audio, 4 video DVD).
     */
    static void driveEvent(int event, int value, int previous) {
        try {
            Class<?> w = Class.forName("vdo.e60.drivesupport.cddvd.DriveJNIWrapper", true, Host.firmware);
            java.lang.reflect.Method inst = w.getDeclaredMethod("getInst");
            inst.setAccessible(true);
            Object drv = inst.invoke(null);
            java.lang.reflect.Method ev = w.getDeclaredMethod("eventReceived", int.class, int.class, short.class, String.class, short.class);
            ev.setAccessible(true);
            ev.invoke(drv, 1, event, (short) value, "", (short) previous);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: drive event " + event, "failed: " + c);
        }
    }

    /** The disc setting's old prefix for a folder inserted as an audio CD (Media > Insert audio CD,
     *  gone: Insert disc tells them apart); dropped when read. */
    static final String AUDIO_CD = "audiocd:";

    /**
     * An audio CD, as the drive tells one from a data disc: a real one in a drive (Windows shows
     * its tracks as Track01.cda ...), or a folder standing in for one: CD tracks as plain audio
     * files (.wav, .flac), no subfolders and no compressed music (.mp3, .wma ...: a folder of those
     * is an MP3 disc, which the unit's media player browses as files).
     */
    static boolean isAudioCd(String path) {
        File f = new File(path);
        File[] files = f.listFiles();
        if (!f.isDirectory() || files == null) return false;
        boolean root = f.getParent() == null, tracks = false;
        for (File k : files) {
            String n = k.getName().toLowerCase();
            if (root && n.endsWith(".cda")) return true;
            if (k.isDirectory() && !k.isHidden()) return false;
            if (n.matches(".*\\.(mp3|wma|m4a|aac|ogg|opus)$")) return false;
            if (n.endsWith(".wav") || n.endsWith(".flac")) tracks = true;
        }
        return tracks;
    }

    /** A disc: a folder or drive root linked at /cddos, an ISO image (a video DVD), an audio CD
     *  (a real one, or a folder of CD tracks: isAudioCd), and announced; null: the empty drive. */
    static synchronized void insertDisc(String folder) {
        Object old = discMedium;
        discMedium = null;
        try {
            if (old != null) admin("mediaDataDeallocated", old);
            Path link = sandboxPath(DISC_MOUNT);
            if (Files.exists(link, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                if (isJunction(link)) unlink(link);
                else if (folder != null) Files.delete(link);   // the empty drive's folder
            }
            Object medium;
            boolean audio = folder != null && isAudioCd(folder);
            boolean video = folder != null && !audio && isVideoDvd(folder);
            dvd = video ? folder : null;
            if (folder == null) {
                Files.createDirectories(link);
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, "", "empty");
                if (old != null) {                                       // the disc out
                    driveEvent(1, 2, 4);                                 // ejecting
                    driveEvent(8, 0, 4);                                 // no medium type
                    driveEvent(1, 0, 2);                                 // no medium
                }
            } else if (audio) {
                // an audio CD: the drive reports it, the CD player plays it
                Files.createDirectories(link);
                Playback.send("cd " + folder);                           // the tracks read first
                driveEvent(1, 1, 0);                                     // inserting
                driveEvent(1, 4, 1);                                     // medium in
                driveEvent(2, 1, 0);                                     // analysing
                driveEvent(8, 3, 0);                                     // CD audio
                driveEvent(2, 5, 1);                                     // stopped
                String name = new File(folder).getName();
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, name.isEmpty() ? folder : name, "cdaudio");
                @SuppressWarnings("unchecked")
                Hashtable<Object, Object> m = (Hashtable<Object, Object>) medium;
                m.put("recognition_type", "pattern");
            } else if (video) {
                // a video DVD: the drive reports it, the player plays it (its files aren't read)
                Files.createDirectories(link);
                driveEvent(1, 1, 0);                                     // inserting
                driveEvent(1, 4, 1);                                     // medium in
                driveEvent(2, 1, 0);                                     // analysing
                driveEvent(8, 4, 0);                                     // a video DVD
                driveEvent(2, 5, 1);                                     // stopped
                String name = new File(folder).getName();
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, name.isEmpty() ? folder : name, "dvdvideo");
                // recognised by the drive, as the media admin marks a CD audio disc: its analysis is done
                @SuppressWarnings("unchecked")
                Hashtable<Object, Object> m = (Hashtable<Object, Object>) medium;
                m.put("recognition_type", "pattern");
            } else {
                if (!run("cmd", "/c", "mklink", "/J", link.toString(), folder)) {
                    Agent.note("host: disc", "cannot link " + link + " to " + folder);
                    return;
                }
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, new File(folder).getName(), "file");
            }
            admin("newMediaData", medium);
            discMedium = medium;
            Playback.send("dvd " + (video ? folder : "-"));   // the DVD player's disc
            if (!audio) Playback.send("cd -");                 // ... and the CD player's
            if (video || audio) Playback.send("dvdvolume " + Playback.volume);
            Agent.note("host: disc", folder == null ? "drive empty"
                                     : (video ? "video DVD inserted: " : audio ? "audio CD inserted: " : "inserted: ") + folder);
        } catch (Throwable t) {
            Agent.note("host: disc", "failed: " + t);
        }
    }

    /** The map disc in the drive (navigation has it), or null. */
    static String mapDisc;

    /**
     * A disc into the one drive (null: the drive emptied), as the unit tells them apart: navigation
     * is asked first (navserver "insertdvd"); a map disc stays with it -- the unit's checks, then its
     * "new navigation DVD" question -- and any other disc goes to the media player (insertDisc), an
     * audio CD to its CD player. False when the drive kept what it had (a map is being
     * copied to the hard disk: the disc cannot be changed now).
     */
    static synchronized boolean changeDisc(String disc) {
        if (mapDisc != null) {
            String r = navAsk("ejectdvd");
            if (r != null && r.startsWith("busy")) {
                tell("The map disc is being copied to the hard disk. It can be ejected when the copy has finished.", true);
                return false;
            }
            mapDisc = null;
            Agent.note("host: disc", "map disc ejected");
        }
        if (disc != null && disc.startsWith(AUDIO_CD)) disc = disc.substring(AUDIO_CD.length());
        if (disc != null && !isAudioCd(disc)) {
            String r = navAsk("insertdvd " + disc);
            if (r == null) {
                Agent.note("host: disc", "navigation not running; " + disc + " goes to the media player");
            } else if (r.startsWith("busy")) {
                tell("A map is being copied to the hard disk. Insert the disc when the copy has finished.", true);
                return false;
            } else if (r.startsWith("ok") || r.startsWith("refused")) {
                insertDisc(null);   // the media player's drive: no disc of its own
                mapDisc = disc;
                if (r.startsWith("ok")) watchMapDisc(disc);
                if (r.startsWith("ok")) {
                    Agent.note("host: disc", "map disc inserted: " + disc + (r.startsWith("ok same") ? " (the same map version as on the hard disk)" : ""));
                } else {
                    Agent.note("host: disc", "map disc refused: " + disc);
                    tell("This map disc fails the unit's checks. The unit would refuse it.\n\nMap disc: " + disc
                         + "\n\nFailed checks:\n" + r.substring(r.indexOf('\n') + 1)
                         + "\nTo use it anyway: Media > Check the map disc as the unit does (off).", true);
                }
                return true;
            }
        }
        insertDisc(disc);
        return true;
    }

    /** Until the map disc leaves the drive: when the firmware ejects it (Cancel on its question,
     *  Eject after the install), the drive is empty, as on the unit, and stays so at the next start. */
    static void watchMapDisc(String disc) {
        Thread t = new Thread(() -> {
            while (true) {
                try { Thread.sleep(2000); } catch (InterruptedException e) { return; }
                synchronized (Media.class) {
                    if (!disc.equals(mapDisc)) return;
                    String r = navAsk("dvd");
                    if (r == null || !r.startsWith("out")) continue;
                    mapDisc = null;
                    HostMenu.SETTINGS.remove("disc");
                    HostMenu.save();
                    Agent.note("host: disc", "the firmware ejected the map disc");
                    return;
                }
            }
        }, "map-disc-watch");
        t.setDaemon(true);
        t.start();
    }

    /** One line to navserver's host port (127.0.0.1:4730); its answer up to "end" (each line with
     *  its newline), or null when navigation is not running. */
    static String navAsk(String line) {
        try (java.net.Socket s = new java.net.Socket()) {
            s.connect(new java.net.InetSocketAddress("127.0.0.1", 4730), 2000);
            s.setSoTimeout(60000);   // the unit's checks of a disc read a few files
            s.getOutputStream().write((line + "\n").getBytes(StandardCharsets.UTF_8));
            s.getOutputStream().flush();
            java.io.BufferedReader in = new java.io.BufferedReader(new java.io.InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
            StringBuilder out = new StringBuilder();
            for (String l; (l = in.readLine()) != null && !l.equals("end");) out.append(l).append('\n');
            return out.toString();
        } catch (Exception e) {
            return null;
        }
    }

    /** A message from the host (not the firmware), off the caller's thread. */
    static void tell(String msg, boolean warning) {
        java.awt.EventQueue.invokeLater(() -> javax.swing.JOptionPane.showMessageDialog(null, msg, "RNS510 Firmware Host",
            warning ? javax.swing.JOptionPane.WARNING_MESSAGE : javax.swing.JOptionPane.INFORMATION_MESSAGE));
    }

    /** A junction the host made: removed (rmdir removes the link, never the folder's files). */
    static boolean unlink(Path link) {
        if (!isJunction(link)) return false;
        return run("cmd", "/c", "rmdir", link.toString());
    }

    static boolean isJunction(Path p) {
        try {
            Object attr = Files.getAttribute(p, "dos:attributes", java.nio.file.LinkOption.NOFOLLOW_LINKS);
            // FILE_ATTRIBUTE_REPARSE_POINT
            return attr instanceof Integer && (((Integer) attr) & 0x400) != 0;
        } catch (Exception e) {
            return false;
        }
    }

    static boolean run(String... cmd) {
        try {
            Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
            p.getInputStream().readAllBytes();
            return p.waitFor() == 0;
        } catch (Exception e) {
            return false;
        }
    }

    /** A MediaData as the native media layer describes a medium. */
    static Object medium(String drive, String mountPoint, String title, String content) throws Exception {
        Class<?> md = Class.forName("vdo.svc.media.MediaData", true, Host.firmware);
        @SuppressWarnings("unchecked")
        Hashtable<Object, Object> m = (Hashtable<Object, Object>) md.getConstructor().newInstance();
        m.put("drive", drive);
        m.put("content", content);
        m.put("mountpoint", mountPoint);
        m.put("device", mountPoint);
        m.put("title", title == null ? "" : title);
        return m;
    }

    static void admin(String method, Object medium) throws Exception {
        Object admin = Host.service("vdo.svc.media.MediaAdmin");
        if (admin == null) throw new IllegalStateException("no media admin");
        Class<?> md = Class.forName("vdo.svc.media.MediaData", true, Host.firmware);
        // through the public interface (the implementation's class isn't public)
        Class.forName("vdo.svc.media.MediaProviderListener", true, Host.firmware).getMethod(method, md).invoke(admin, medium);
    }
}
