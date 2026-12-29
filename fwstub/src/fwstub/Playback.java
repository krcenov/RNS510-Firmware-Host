// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Map;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * The unit's file players: the native side of vdo.mm.devices.fileplayer.FilePlayer (one per
 * format, MP3 and WMA, made by the content player vdo.mm.cp2.ca.player.Player) and of the
 * event queue it answers through, vdo.mm.svc.dispatcher.JNIDispatcher.
 *
 * The players' commands go to mediaserver (Media Foundation, 127.0.0.1:4720), which plays
 * the files through the PC's sound output; its replies come back as the native player's
 * events (vdo.mm.cp2.ca.player.PlayerHandler.onJNIEvent): 100 started, 102 stopped, 104
 * paused, 106 realized, 110 end of the file, 111 elapsed time, 113 total time, 121 file
 * set, 123 position set, 125 play mode set. An event is the dispatcher's message: four
 * ints (each the byte 1 and 4 bytes little-endian): 0, the event handler's handle, the
 * event, the value (0 = done; else an error code, or the time in ms for 111 and 113).
 */
final class Playback {
    private Playback() {}

    static final int PORT = 4720;

    static final int STARTED = 100, STOPPED = 102, PAUSED = 104, REALIZED = 106, EOM = 110,
                     ELAPSED = 111, TOTAL_TIME = 113, LOCATOR_SET = 121, POSITION_SET = 123,
                     PLAYMODE_SET = 125;
    /** PlayerHandler's error for a file that can't be played (UNKNOWN_FORMAT). */
    static final int UNKNOWN_FORMAT = 105;

    /** A player: its dispatcher handle and whether a file is set. */
    static final class P {
        final int handler;
        volatile boolean opened;
        P(int handler) { this.handler = handler; }
    }

    static final Map<Integer, P> PLAYERS = new ConcurrentHashMap<>();
    static int nextId = 1;

    // ---- the dispatcher's queue (JNIDispatcher: create, waitForMsg, getMsgData, terminate)

    static final BlockingQueue<byte[]> EVENTS = new LinkedBlockingQueue<>();
    static final byte[] END = new byte[0];
    static final ThreadLocal<byte[]> CURRENT = new ThreadLocal<>();

    static void event(P p, int event, int value) {
        byte[] m = new byte[20];
        int[] v = {0, p.handler, event, value};
        for (int i = 0; i < 4; i++) {
            m[i * 5] = 1;
            for (int b = 0; b < 4; b++) m[i * 5 + 1 + b] = (byte) (v[i] >> (8 * b));
        }
        EVENTS.add(m);
    }

    /** waitForMsg(queue): the next message's length (0 = the queue ends). */
    static int waitForMsg() {
        byte[] m = (byte[]) Host.take(EVENTS);
        if (m == END) return 0;
        CURRENT.set(m);
        return m.length;
    }

    /** getMsgData(queue, buffer): the message waited for, into the buffer. */
    static int getMsgData(byte[] buf) {
        byte[] m = CURRENT.get();
        if (m == null) return 0;
        int n = Math.min(m.length, buf.length);
        System.arraycopy(m, 0, buf, 0, n);
        return n;
    }

    static void terminate() {
        EVENTS.add(END);
    }

    // ---- the connection to mediaserver

    static Socket socket;
    static OutputStream out;

    static synchronized boolean send(String line) {
        try {
            if (socket == null || socket.isClosed()) connect();
            out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            return true;
        } catch (Exception e) {
            Agent.note("host: media server", "can't send '" + line + "': " + e);
            socket = null;
            return false;
        }
    }

    static void connect() throws Exception {
        socket = new Socket("127.0.0.1", PORT);
        socket.setTcpNoDelay(true);
        out = socket.getOutputStream();
        Socket s = socket;
        Thread t = new Thread(() -> read(s), "fwstub host: media server");
        t.setDaemon(true);
        t.start();
        Agent.note("host: media server", "connected on 127.0.0.1:" + PORT);
    }

    static void read(Socket s) {
        try (BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8))) {
            for (String line; (line = in.readLine()) != null; ) reply(line.trim().split(" "));
        } catch (Exception e) {
            Agent.note("host: media server", "connection ended: " + e);
        }
    }

    /** A reply of mediaserver as the player's event (or the DVD player's MOST message). */
    static void reply(String[] r) {
        if (r.length >= 3 && (r[0].equals("most") || r[0].equals("cdmost"))) {   // the DVD / CD player's MOST message
            String hex = r.length > 3 ? r[3] : "";
            byte[] d = new byte[hex.length() / 2];
            for (int i = 0; i < d.length; i++) d[i] = (byte) Integer.parseInt(hex.substring(2 * i, 2 * i + 2), 16);
            if (r[0].equals("most")) Most.dvdReply(Integer.parseInt(r[1]), Integer.parseInt(r[2]), d);
            else Most.cdReply(Integer.parseInt(r[1]), Integer.parseInt(r[2]), d);
            return;
        }
        if (r.length >= 3 && r[0].equals("uvoend")) {   // a voice announcement spoken: the end, with its token
            P v = PLAYERS.get(Integer.parseInt(r[1]));
            if (v != null) event(v, EOM, Integer.parseInt(r[2]));
            return;
        }
        if (r.length < 2) return;
        P p = PLAYERS.get(Integer.parseInt(r[1]));
        if (p == null) return;
        long v = r.length > 2 ? Long.parseLong(r[2]) : 0;
        switch (r[0]) {
            case "opened":
                p.opened = true;
                event(p, LOCATOR_SET, 0);
                // the file's length (VBR files too: the decoder knows it); -2 if unknown
                event(p, TOTAL_TIME, v > 0 ? (int) Math.min(v, Integer.MAX_VALUE) : -2);
                break;
            case "error":
                p.opened = false;
                event(p, LOCATOR_SET, UNKNOWN_FORMAT);
                break;
            case "playing": event(p, STARTED, 0); break;
            case "paused": event(p, PAUSED, 0); break;
            case "stopped": event(p, STOPPED, 0); break;
            case "seeked": event(p, POSITION_SET, 0); break;
            case "mode": event(p, PLAYMODE_SET, 0); break;
            case "end": event(p, EOM, 0); break;
            case "pos": if (v > 0) event(p, ELAPSED, (int) v); break;
            default: break;
        }
    }

    /** The loudspeakers' volume, 0..100: the amplifier's main channel in dB (1/100 dB from the
     *  firmware), linear in dB from -70 dB (silent) to 0 dB (full). */
    static volatile int volume = 50;

    static void volume(short centiDb) {
        int v = (int) Math.round(Math.max(0, Math.min(100, (centiDb + 7000) / 70.0)));
        if (v == volume) return;
        volume = v;
        for (Integer id : PLAYERS.keySet()) send("volume " + id + " " + v);
        send("dvdvolume " + v);   // the drive's players (DVD, CD)
        send("radiovolume " + v); // the simulated radio stations
    }

    /** The navigation channel's volume (the amplifier's mixing sink), 0..100: the voice's. */
    static void navVolume(short centiDb) {
        int v = (int) Math.round(Math.max(0, Math.min(100, (centiDb + 7000) / 70.0)));
        send("uvovolume " + v);
    }

    // ---- UVOPlayer: the navigation's voice output (vdo.viva.synthesis.uvo.UVOPlayer, static
    // natives): create(handler, name), realize (106), start (100), stop (102), and
    // setMediaList(player, items, token): 121 at once, 110 with the token when the list is
    // spoken (mediaserver, Windows' speech; an empty list: at once)

    static int uvoList(int id, String[] items, int token) {
        P p = PLAYERS.get(id);
        if (p == null) return -1;
        event(p, LOCATOR_SET, 0);
        if (items == null || items.length == 0) {
            event(p, EOM, token);
            return 0;
        }
        StringBuilder b = new StringBuilder("uvo " + id + " " + token + " ");
        for (int i = 0; i < items.length; i++) {
            if (i > 0) b.append('\u001f');
            String it = items[i].replace('\n', ' ');
            // a prompt's voice image: a unit path (/tffs0/...), in the sandbox
            int hash = it.lastIndexOf('#');
            if (it.startsWith("filecontainer:") && hash > 14)
                it = "filecontainer:" + new File(it.substring(14, hash)).getAbsolutePath() + it.substring(hash);
            b.append(it);
        }
        if (!send(b.toString())) event(p, EOM, token);
        return 0;
    }

    /** SVOX's voices: one per language with voice prompts (/tffs0/data/speech/uvo/<llCC>). */
    static String[] svoxVoices() {
        String[] langs = new File("/tffs0/data/speech/uvo").list();
        java.util.List<String> v = new java.util.ArrayList<>();
        for (String l : langs == null ? new String[0] : langs)
            if (l.length() == 4) v.add("svox" + l.substring(0, 2) + "-" + l.substring(2) + "16");
        return v.toArray(new String[0]);
    }

    // ---- FilePlayer

    /** create(type, dispatcher handle): the player's handle. */
    static synchronized int create(String type, int handler) {
        int id = nextId++;
        PLAYERS.put(id, new P(handler));
        Agent.note("host: file player", type + " -> " + id);
        return id;
    }

    static int realize(int id) {
        P p = PLAYERS.get(id);
        if (p == null) return -1;
        event(p, REALIZED, 0);
        return 0;
    }

    /** setMediaLocator(handle, path[, from ms]): "" releases the file. */
    static int locator(int id, String path, int fromMs) {
        P p = PLAYERS.get(id);
        if (p == null) return -1;
        if (path == null || path.isEmpty()) {
            if (p.opened) send("stop " + id);
            p.opened = false;
            event(p, LOCATOR_SET, 0);
            return 0;
        }
        // a unit path (/sda/..., /cddos/..., /hdb1/...) in the sandbox
        String file = new File(path).getAbsolutePath();
        if (!send("open " + id + " " + fromMs + " " + file)) event(p, LOCATOR_SET, UNKNOWN_FORMAT);
        else send("volume " + id + " " + volume);
        return 0;
    }

    /** start, stop, pause, setMediaTime, setPlayMode: to mediaserver; without a file, done at once. */
    static int command(int id, String verb, int event, String args) {
        P p = PLAYERS.get(id);
        if (p == null) return -1;
        if (!p.opened || !send(verb + " " + id + args)) event(p, event, 0);
        return 0;
    }

    static int close(int id) {
        P p = PLAYERS.remove(id);
        if (p != null) send("close " + id);
        return 0;
    }

    /**
     * The video layer, vdo.mm.p2.video.VideoInRendererToUGL: on the unit it puts the video
     * input (DVD, TV, AUX, the rear-view camera; selectVideoSource) on the display under the
     * graphics, in the aperture (videoInStart(clip, aperture): x, y, width, height), until
     * videoInStop. Here mediaserver shows its video window there, under the screen window.
     */
    static int videoIn(String what, Object[] a) {
        switch (what) {
            case "start": {
                int[] ap = (int[]) a[3];
                if (ap != null && ap.length >= 4) send("video show " + ap[0] + " " + ap[1] + " " + ap[2] + " " + ap[3]);
                videoInputOn = true;
                videoInputsChanged();
                break;
            }
            case "aspect": {   // adjustDisplayAspectRatio(norm, clip, aperture): the running video's new aperture
                int[] ap = (int[]) a[4];
                if (ap != null && ap.length >= 4) send("video show " + ap[0] + " " + ap[1] + " " + ap[2] + " " + ap[3]);
                break;
            }
            case "bounds":   // setApertureBounds(x, y, width, height): the video moved
                send("video show " + a[2] + " " + a[3] + " " + a[4] + " " + a[5]);
                break;
            case "stop":
                videoInputOn = false;
                videoInputsChanged();
                send("video hide");
                break;
            case "source":
                videoSource = ((Number) a[2]).intValue();
                Agent.note("host: video source", videoSource + " -> " + videoInputPicture(videoSource));
                videoInputsChanged();
                break;
            default: break;
        }
        return 0;
    }

    /**
     * The unit's video inputs (VideoInNetwork's sources, from the firmware's configuration: 1 a
     * second input; 2 the DVD drive; 3 the TV tuner, TV or AUX video; 5 the rear-view camera) and the
     * pictures the host gives them (the menu's choices): the camera a webcam or a video file, TV
     * and AUX a video file, played looping by mediaserver on the video layer. The DVD drive's is
     * the DVD player's own. "-": none. TV and AUX come with their sound, heard while the unit's
     * crossbar connects the tuner's audio (0x2f) -- also after the unit left their screen, as a
     * source plays on under the navigation: the picture is then hidden, the sound goes on.
     */
    static volatile int videoSource = 2;
    static volatile boolean videoInputOn;

    static String videoInputPicture(int source) {
        // input 3: the TV tuner's output, TV or its AV input as the tuner switched (Car.tvSource)
        String key = source == 5 ? "rvcsource" : source == 3 ? (Car.tvSource == 0 ? "tvsource" : "auxsource") : source == 1 ? "auxsource" : null;
        String v = key == null ? null : HostMenu.SETTINGS.getProperty(key);
        if (v == null || v.isEmpty()) return "-";
        if (v.equals("webcam")) return "dshow://";
        return v.startsWith("file:") ? v.substring(5) : "-";
    }

    static final int TV_AUDIO = 0x2f;

    /**
     * mediaserver's video input, after a change of the screen's input, the menu's pictures, the
     * tuner's source or the crossbar: "videoinput <sound 0|1> <picture>".
     */
    static synchronized void videoInputsChanged() {
        boolean tvHeard = CROSSBAR.containsValue(TV_AUDIO);
        String picture = "-";
        boolean sound = false;
        if (videoInputOn) {
            picture = videoInputPicture(videoSource);
            sound = tvHeard && (videoSource == 3 || videoSource == 1);
        } else if (tvHeard) {
            picture = videoInputPicture(3);
            sound = true;
        }
        send("videoinput " + (sound ? 1 : 0) + " " + picture);
    }

    /**
     * The unit's audio crossbar (vdo.cp2.media.net.xc.XCNative): the firmware connects an input to
     * an output -- inputs (the configuration's 02.00.00.xx): 0x0e compressed audio (the file
     * players), 0x28 the DVD drive's video audio, 0x29 its CD audio, 0x2f TV, 0x2c / 0x2d the
     * I2S inputs; outputs (03.00.00.xx) the amplifier's and the encoder's. On the PC every player
     * plays on its own: the drive's players (which go on playing when the unit switches to
     * another source, as a drive does) are heard while their input is connected, muted otherwise;
     * the TV tuner's sound plays while its input is connected (videoInputsChanged); the file
     * players are stopped by the firmware itself.
     */
    static final java.util.Map<Integer, Integer> CROSSBAR = new java.util.concurrent.ConcurrentHashMap<>();

    static int crossbar(boolean connect, int input, int output) {
        if (connect) CROSSBAR.put(output, input);
        else CROSSBAR.remove(output, input);
        Agent.note("host: audio crossbar", (connect ? "connect " : "disconnect ") + Integer.toHexString(input) + " -> " + Integer.toHexString(output));
        java.util.Set<Integer> on = new java.util.HashSet<>(CROSSBAR.values());
        send("inputs " + (on.contains(0x28) ? 1 : 0) + " " + (on.contains(0x29) ? 1 : 0));   // the drive's: DVD, CD
        if (input == TV_AUDIO) videoInputsChanged();
        return 0;
    }

    /** The bridge's natives of FilePlayer and JNIDispatcher (null: not one of them). */
    static Object apply(String key, Object[] a) {
        switch (key) {
            case "vdo.mm.p2.video.VideoInRendererToUGL.videoInStart([I[I)I": return videoIn("start", a);
            case "vdo.mm.p2.video.VideoInRendererToUGL.videoInStop()I": return videoIn("stop", a);
            case "vdo.mm.p2.video.VideoInRendererToUGL.setApertureBounds(IIII)I": return videoIn("bounds", a);
            case "vdo.mm.p2.video.VideoInRendererToUGL.adjustDisplayAspectRatio(S[I[I)I": return videoIn("aspect", a);
            case "vdo.mm.p2.video.VideoInRendererToUGL.selectVideoSource(B)I": return videoIn("source", a);
            case "vdo.mm.p2.video.VideoInRendererToUGL.isSignalPresent(Z)Z": return true;
            case "vdo.cp2.media.net.xc.XCNative.connectEntAudio(SSZ)I": return crossbar(true, ((Number) a[2]).intValue(), ((Number) a[3]).intValue());
            case "vdo.cp2.media.net.xc.XCNative.disconnectEntAudio(SS)I": return crossbar(false, ((Number) a[2]).intValue(), ((Number) a[3]).intValue());
            // the display's layers (vdo.awt.layer.Layer): 0 the graphics, 1 video, 2 the map; a
            // layer's native id is its key + 1; the video layer's visibility -> mediaserver. The
            // layers are there once the start sequence is over (firmware 900's media player,
            // setting up its video sources during it, waits forever when it finds one).
            case "vdo.awt.layer.Layer.getMaxNumberLayers()I": return 3;
            case "vdo.awt.layer.Layer.getNativeLayerId(I)I": return Host.startupOver ? (Integer) a[2] + 1 : 0;
            case "vdo.awt.layer.Layer.setVisible(IZ)V":
                if ((Integer) a[2] == 2) send("video layer " + ((Boolean) a[3] ? 1 : 0));
                return null;
            // SVOX, the speech synthesiser beside the recorded prompts: its words reach the voice
            // player as the list's tts: entries (mediaserver speaks them), so it only has to be
            // there: a 16 kHz voice per installed language (<name><lang>-<COUNTRY>16)
            case "com.svox.svdo.SvoxNative.getVoices(Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;": return svoxVoices();
            case "com.svox.svdo.SvoxNative.createSynthesizer(Ljava/lang/String;)J": return 1L;
            case "com.svox.svdo.SvoxNative.getServiceId(J)Ljava/lang/String;": return "SVOX";
            case "vdo.viva.synthesis.uvo.UVOPlayer.init()I":
            case "vdo.viva.synthesis.uvo.UVOPlayer.deinit()I": return 0;
            case "vdo.viva.synthesis.uvo.UVOPlayer.create(ILjava/lang/String;)I": return create("voice " + a[3], (Integer) a[2]);
            case "vdo.viva.synthesis.uvo.UVOPlayer.realize(I)I": return realize((Integer) a[2]);
            case "vdo.viva.synthesis.uvo.UVOPlayer.deallocate(I)I":
            case "vdo.viva.synthesis.uvo.UVOPlayer.destroy(I)I": PLAYERS.remove((Integer) a[2]); return 0;
            case "vdo.viva.synthesis.uvo.UVOPlayer.start(I)I": {
                P p = PLAYERS.get((Integer) a[2]);
                if (p != null) event(p, STARTED, 0);
                return 0;
            }
            case "vdo.viva.synthesis.uvo.UVOPlayer.stop(I)I": {
                P p = PLAYERS.get((Integer) a[2]);
                send("uvostop");
                if (p != null) event(p, STOPPED, 0);
                return 0;
            }
            case "vdo.viva.synthesis.uvo.UVOPlayer.setMediaList(I[Ljava/lang/String;I)I":
                return uvoList((Integer) a[2], (String[]) a[3], (Integer) a[4]);
            case "vdo.mm.svc.dispatcher.JNIDispatcher.create(I)I": return 1;
            case "vdo.mm.svc.dispatcher.JNIDispatcher.destroy(I)I": return 0;
            case "vdo.mm.svc.dispatcher.JNIDispatcher.terminate(I)I": terminate(); return 0;
            case "vdo.mm.svc.dispatcher.JNIDispatcher.waitForMsg(I)I": return waitForMsg();
            case "vdo.mm.svc.dispatcher.JNIDispatcher.getMsgData(I[B)I": return getMsgData((byte[]) a[3]);
            case "vdo.mm.devices.fileplayer.FilePlayer.create(Ljava/lang/String;I)I": return create((String) a[2], (Integer) a[3]);
            case "vdo.mm.devices.fileplayer.FilePlayer.realize(I)I": return realize((Integer) a[2]);
            case "vdo.mm.devices.fileplayer.FilePlayer.deallocate(I)I":
            case "vdo.mm.devices.fileplayer.FilePlayer.destroy(I)I": return close((Integer) a[2]);
            case "vdo.mm.devices.fileplayer.FilePlayer.setMediaLocator(ILjava/lang/String;)I":
                return locator((Integer) a[2], (String) a[3], -1);
            case "vdo.mm.devices.fileplayer.FilePlayer.setMediaLocatorAndTime(ILjava/lang/String;I)I":
                return locator((Integer) a[2], (String) a[3], (Integer) a[4]);
            case "vdo.mm.devices.fileplayer.FilePlayer.setMediaTime(II)I":
                return command((Integer) a[2], "seek", POSITION_SET, " " + a[3]);
            case "vdo.mm.devices.fileplayer.FilePlayer.setPlayMode(III)I":
                return command((Integer) a[2], "mode", PLAYMODE_SET, " " + a[3] + " " + a[4]);
            case "vdo.mm.devices.fileplayer.FilePlayer.start(I)I": return command((Integer) a[2], "play", STARTED, "");
            case "vdo.mm.devices.fileplayer.FilePlayer.stop(I)I": return command((Integer) a[2], "stop", STOPPED, "");
            case "vdo.mm.devices.fileplayer.FilePlayer.pause(I)I": return command((Integer) a[2], "pause", PAUSED, "");
            default: return NONE;
        }
    }

    /** apply()'s answer for a key that isn't one of its natives. */
    static final Object NONE = new Object();
}
