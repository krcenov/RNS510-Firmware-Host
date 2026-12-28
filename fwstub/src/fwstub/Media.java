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
    static volatile Object sdMedium;   // the MediaData announced for the card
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

    /** The card: the folder linked at /sda and announced; an earlier card is ejected first. */
    static synchronized void insertSd(String folder) {
        ejectSd();
        Path link = sandboxPath(SD_MOUNT);
        try {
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
            Agent.note("host: SD card", "inserted: " + folder);
        } catch (Throwable t) {
            Agent.note("host: SD card", "failed: " + t);
        }
    }

    static synchronized void ejectSd() {
        Object medium = sdMedium;
        sdMedium = null;
        try {
            if (medium != null) admin("mediaDataDeallocated", medium);
        } catch (Throwable t) {
            Agent.note("host: SD card", "eject failed: " + t);
        }
        Path link = sandboxPath(SD_MOUNT);
        if (Files.exists(link, java.nio.file.LinkOption.NOFOLLOW_LINKS)) unlink(link);
        if (medium != null) Agent.note("host: SD card", "ejected");
    }

    /** A disc: the folder linked at /cddos and announced; null: the empty drive. */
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
            if (folder == null) {
                Files.createDirectories(link);
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, "", "empty");
            } else {
                if (!run("cmd", "/c", "mklink", "/J", link.toString(), folder)) {
                    Agent.note("host: disc", "cannot link " + link + " to " + folder);
                    return;
                }
                medium = medium("Internal.Drive.DVD", DISC_MOUNT, new File(folder).getName(), "file");
            }
            admin("newMediaData", medium);
            discMedium = medium;
            Agent.note("host: disc", folder == null ? "drive empty" : "inserted: " + folder);
        } catch (Throwable t) {
            Agent.note("host: disc", "failed: " + t);
        }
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
