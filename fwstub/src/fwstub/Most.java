// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;

/**
 * The car's MOST bus as the unit's native MOST stack reports it to the Java side
 * (vdo.most.impl.net.NetWrapper, whose static receive* methods the native stack calls):
 * the network's state (receiveConfigStatus) and, per function block on the bus, its state
 * (receiveFBlockStatus: FBlock id, instance, available, 1). A shadow of a function block
 * (the Java proxy of a device: the amplifier, the SD and hard disk drives, ...) is told the
 * device is there with a NetAvailableEvent and starts talking to it.
 *
 * The host announces the devices a car with this unit has (the built-in amplifier); the messages the
 * shadows then send go nowhere (the native send is a stub), as to a device that doesn't
 * answer.
 */
final class Most {
    private Most() {}

    /** The unit's built-in amplifier: function block RadioAmplifier (0xF3), one instance per
     *  sink (0x80 and up; the loudspeaker channels of vdo.mm.audio.p2 bind to them by sink
     *  id). With it the channels go available, and with them the loudspeaker renderer every
     *  played source waits for. (0x22, AudioAmplifier, is the optional external amplifier of
     *  the Dynaudio sound system.) */
    static final int RADIO_AMPLIFIER = 0xF3, FIRST_SINK = 0x80;
    /** ... and its audio router (RadioRouter, the same function block, instance 1): it puts a
     *  source on an amplifier channel (SourceSelect); a source plays once its route is set. */
    static final int ROUTER = 1;
    /** The DVD video player (DVDVideoPlayer, 0x34, instance 0x10): the unit's DVD drive's
     *  player; its messages go to mediaserver, which plays the disc. */
    static final int DVD_PLAYER = 0x34, DVD_INST = 0x10;
    /** The drive's audio CD player (AudioDiskPlayer, 0x31, instance 0x30: the firmware's
     *  configuration, Shadow.InstID 48, of the shadow its CD source uses; the block's other
     *  instances are other devices' -- CD changers -- the car doesn't have): played by
     *  mediaserver too. */
    static final int CD_PLAYER = 0x31, CD_INST = 0x30;
    /** The Dynaudio sound system's amplifier (BAP AudioAmplifier, 0x22, instance 0x22), coded
     *  instead of the built-in one (Coding: Amplifier; /settings/audio AmplifierConstellation 6). */
    static final int BAP_AMP = 0x22, BAP_AMP_INST = 0x22;
    static final int BAP_FSG_SETUP = 526, BAP_FSG_OPERATION_STATE = 527, POWER_AMP_ON = 528, CONNECT = 529,
                     BAP_CHANGE_VOLUME = 533, CURRENT_VOLUME = 534;
    static volatile byte[] bapVolume = {20, 20, 20, 20};
    /** The amplifier's array functions: Connect, InputGainOffset, DynamicRangeProcessing,
     *  Balance, Fader, Bass, Midtone, Treble, Loudness, Subwoofer, SurroundMode, SurroundLevel. */
    static final java.util.Set<Integer> BAP_ARRAYS = java.util.Set.of(CONNECT, 530, 532, 535, 536, 537, 538, 539, 540, 541, 543, 544);
    /** The amplifier's beep generator (BeepGeneration, 0x91, instance 0x10): sine tones and
     *  chimes (touch clicks, confirmations); played by mediaserver. */
    static final int BEEPER = 0x91, BEEPER_INST = 0x10;
    static final int SINE_FREQ = 0x200, CHIME_CURVE = 0x201, SINE = 0x202, CHIME = 0x203;
    static final byte OP_PROCESSING = 0x0B;
    static volatile int sineHz = 1000, chimeCurve = 1;

    static Class<?> wrapper() throws Exception {
        return Class.forName("vdo.most.impl.net.NetWrapper", true, Host.firmware);
    }

    static Object instance() throws Exception {
        Field f = wrapper().getDeclaredField("instance");
        f.setAccessible(true);
        return f.get(null);
    }

    /** The shadows the firmware made: {fblock, instance} each. */
    static List<int[]> shadows() throws Exception {
        Object w = instance();
        List<int[]> out = new ArrayList<>();
        if (w == null) return out;
        Method m = wrapper().getMethod("listGenericPeers");
        m.setAccessible(true);
        for (Object id : (Object[]) m.invoke(w)) {
            Method f = id.getClass().getMethod("getFBlockID"), i = id.getClass().getMethod("getInstID");
            f.setAccessible(true);
            i.setAccessible(true);
            int[] fb = {(Short) f.invoke(id), (Short) i.invoke(id)};
            if (out.stream().noneMatch(o -> o[0] == fb[0] && o[1] == fb[1])) out.add(fb);
        }
        return out;
    }

    static final java.util.concurrent.ExecutorService REPLIES = java.util.concurrent.Executors.newSingleThreadExecutor(r -> {
        Thread th = new Thread(r, "fwstub host: MOST replies");
        th.setDaemon(true);
        return th;
    });

    static final int FADE_IN_OUT = 0x200, FADE_INFO = 0x201, SOURCE_SELECT = 0x200, CHANGE_VOLUME = 0x202;
    /** The loudspeakers' main (entertainment) channel's sink. */
    static final int MAIN_SINK = 0x80;
    /** ... and the mixing sink of the navigation announcements. */
    static final int NAV_SINK = 0x82;
    static final byte OP_STATUS = 0x0C;

    /**
     * NetWrapper.SendMsgToNative(device, fblock, instance, function, op type, length, data): a
     * message to a device on the bus. The built-in amplifier answers its fades as the unit's
     * does: SetFadeInOut (0x200, data[0] 1 = fade out, 0 = fade in) -> FadeInfo status (0x201:
     * 2 muted, 0 unmuted); a source starts playing only after its fade-out is confirmed. The
     * router confirms a SourceSelect (0x200: the channel, the source) with its status, the
     * same data. The main channel's ChangeVolume (0x202, a word: 1/100 dB, -8000 = mute) is
     * the volume of the PC's sound output (fwstub.Playback). The DVD player's messages go to
     * mediaserver, which plays the disc and answers as the player. Everything else gets no
     * answer.
     */
    static boolean send(int dev, int fblock, int inst, int fkt, int op, byte[] data) {
        if (fblock == BEEPER && inst == BEEPER_INST) return beep(dev, fkt, op, data);
        if (Car.handles(fblock, inst)) return Car.send(dev, fblock, inst, fkt, op, data);   // the car's control units
        if (Phone.handles(fblock, inst)) return Phone.send(dev, fblock, inst, fkt, op, data);   // the phone box
        if (Cluster.handles(fblock, inst)) return Cluster.send(dev, fblock, inst, fkt, op, data);   // the instrument cluster
        if (Tuner.handles(fblock, inst)) return Tuner.send(dev, fblock, inst, fkt, op, data);       // the AM/FM tuner
        if (fblock == BAP_AMP && inst == BAP_AMP_INST) return bapAmp(dev, fkt, op, data);
        if (fblock == CD_PLAYER && inst == CD_INST) {   // the CD player: played by mediaserver
            cdDevice = dev;
            StringBuilder h = new StringBuilder();
            for (int i = 0; data != null && i < data.length; i++) h.append(String.format("%02x", data[i]));
            Playback.send("cdmost " + fkt + " " + op + " " + h);
            return true;
        }
        if (fblock == DVD_PLAYER && inst == DVD_INST) {   // the DVD player: played by mediaserver
            dvdDevice = dev;
            StringBuilder h = new StringBuilder();
            for (int i = 0; data != null && i < data.length; i++) h.append(String.format("%02x", data[i]));
            Playback.send("most " + fkt + " " + op + " " + h);
            return true;
        }
        if (fblock == RADIO_AMPLIFIER && inst == MAIN_SINK && fkt == CHANGE_VOLUME && data != null && data.length >= 2)
            Playback.volume((short) (((data[0] & 0xFF) << 8) | (data[1] & 0xFF)));
        if (fblock == RADIO_AMPLIFIER && inst == NAV_SINK && fkt == CHANGE_VOLUME && data != null && data.length >= 2)
            Playback.navVolume((short) (((data[0] & 0xFF) << 8) | (data[1] & 0xFF)));
        if (fblock == RADIO_AMPLIFIER && inst == ROUTER && fkt == SOURCE_SELECT && op == 0 && data != null) {
            if (data.length >= 2) Agent.note("host: audio route", "channel " + (data[0] & 0xFF) + " <- source " + (data[1] & 0xFF));
            byte[] status = data.clone();
            REPLIES.execute(() -> reply(dev, fblock, inst, SOURCE_SELECT, OP_STATUS, status));
        } else if (fblock == RADIO_AMPLIFIER && inst >= FIRST_SINK && fkt == FADE_IN_OUT && op == 0 && data != null && data.length > 0) {
            byte state = (byte) (data[0] == 1 ? 2 : 0);
            REPLIES.execute(() -> reply(dev, fblock, inst, FADE_INFO, OP_STATUS, new byte[]{state}));
        }
        return true;
    }

    /**
     * The beep generator: the sine's frequency (a word, Hz) and the chime's curve (a byte) are
     * set first and confirmed with their status; a StartResult (op 2, the length in ms) plays
     * the tone, answered with Processing, then the Result once its time is over; Abort (op 1)
     * cuts it off.
     */
    static final java.util.concurrent.ScheduledExecutorService BEEPS =
        java.util.concurrent.Executors.newSingleThreadScheduledExecutor(r -> {
            Thread th = new Thread(r, "fwstub host: beeps");
            th.setDaemon(true);
            return th;
        });
    static java.util.concurrent.ScheduledFuture<?> beepEnd;

    static synchronized boolean beep(int dev, int fkt, int op, byte[] data) {
        int word = data != null && data.length >= 2 ? ((data[0] & 0xFF) << 8) | (data[1] & 0xFF) : 0;
        if ((fkt == SINE_FREQ || fkt == CHIME_CURVE) && (op == 0 || op == 2) && data != null && data.length > 0) {
            if (fkt == SINE_FREQ) sineHz = word;
            else chimeCurve = data[0] & 0xFF;
            byte[] status = data.clone();
            REPLIES.execute(() -> reply(dev, BEEPER, BEEPER_INST, fkt, OP_STATUS, status));
        } else if ((fkt == SINE || fkt == CHIME) && op == 2) {
            int ms = Math.max(20, word);
            Playback.send(fkt == SINE ? "beep sine " + sineHz + " " + ms : "beep chime " + chimeCurve + " " + ms);
            if (beepEnd != null) beepEnd.cancel(false);
            REPLIES.execute(() -> reply(dev, BEEPER, BEEPER_INST, fkt, OP_PROCESSING, new byte[0]));
            byte[] result = {(byte) (ms >> 8), (byte) ms};
            beepEnd = BEEPS.schedule(() -> REPLIES.execute(() -> reply(dev, BEEPER, BEEPER_INST, fkt, OP_STATUS, result)),
                                     ms, java.util.concurrent.TimeUnit.MILLISECONDS);
        } else if ((fkt == SINE || fkt == CHIME) && op == 1) {
            Playback.send("beepstop");
            if (beepEnd != null) beepEnd.cancel(false);
            REPLIES.execute(() -> reply(dev, BEEPER, BEEPER_INST, fkt, OP_STATUS, new byte[]{0, 0}));
        }
        return true;
    }

    static volatile int cdDevice;

    /**
     * The Dynaudio amplifier: available (FBlockAvailability 0, set up, in normal operation); it
     * powers on and connects sources when asked (PowerAmpOn and ChangeVolume are methods:
     * StartResult answered with Processing and the Result); its volumes (four channels, in steps
     * 0..255: the unit's volume x 8 with the coded curves, HostMenu.audioCoding) are the PC's:
     * the main channel the players', the mixing channel the voice's. Other settings (balance,
     * fader, bass, ...) are confirmed as set.
     */
    static boolean bapAmp(int dev, int fkt, int op, byte[] data) {
        if (fkt == 1) {                      // notifications: the statuses
            if (op == 0 && data != null && data.length > 0)
                for (int f : new int[]{FBLOCK_AVAILABILITY, BAP_FSG_SETUP, BAP_FSG_OPERATION_STATE, CURRENT_VOLUME})
                    bapStatus(dev, f);
            return true;
        }
        if (op == 1) { bapStatus(dev, fkt); return true; }
        if (op == 2 && (fkt == POWER_AMP_ON || fkt == BAP_CHANGE_VOLUME)) {
            byte[] result = data == null ? new byte[0] : data.clone();
            if (fkt == BAP_CHANGE_VOLUME && data != null && data.length >= 4) {
                // [volume of channel 0..3 (steps 0..255), their ramp times, 0]; the result: 0, done
                bapVolume = java.util.Arrays.copyOf(data, 4);
                Agent.note("host: Dynaudio amplifier", "volume " + (data[0] & 0xFF) + " / " + (data[1] & 0xFF) + " / " + (data[2] & 0xFF) + " / " + (data[3] & 0xFF));
                Playback.volume(stepDb(data[0] & 0xFF));     // the main channel: the PC's sound
                Playback.navVolume(stepDb(data[1] & 0xFF));  // the mixing channel: the voice
                result = new byte[]{0};
            }
            byte[] answer = result;
            REPLIES.execute(() -> reply(dev, BAP_AMP, BAP_AMP_INST, fkt, OP_PROCESSING, answer));
            REPLIES.execute(() -> reply(dev, BAP_AMP, BAP_AMP_INST, fkt, OP_STATUS, answer));
            if (fkt == BAP_CHANGE_VOLUME) bapStatus(dev, CURRENT_VOLUME);
            return true;
        }
        if ((op == 0 || op == 2) && data != null) {
            byte[] status = data.clone();
            if (BAP_ARRAYS.contains(fkt) && data.length >= 5) {
                // an array: [record, start (word), count (word), elements]; its status has the
                // element size after the count (3: a position word and the value, record bit 6;
                // else 1, the value)
                status = new byte[data.length + 1];
                System.arraycopy(data, 0, status, 0, 5);
                status[5] = (byte) ((data[0] & 64) != 0 ? 3 : 1);
                System.arraycopy(data, 5, status, 6, data.length - 5);
            }
            byte[] s = status;
            REPLIES.execute(() -> reply(dev, BAP_AMP, BAP_AMP_INST, fkt, OP_STATUS, s));
        }
        return true;
    }

    static final int FBLOCK_AVAILABILITY = 512;

    /** The unit's volume curve of the built-in amplifier (its VolumeCurves 1: volume 0..30 ->
     *  1/100 dB), for the Dynaudio amplifier's steps (its curve 2: volume x 8): a volume sounds
     *  the same with either amplifier. */
    static final int[] VOLUME_DB = {-8000, -7900, -7000, -6500, -6000, -5600, -5200, -4800, -4400, -4000, -3700, -3400, -3100,
                                    -2800, -2500, -2200, -2000, -1800, -1600, -1400, -1200, -1000, -800, -700, -600, -500,
                                    -400, -300, -200, -100, 0};

    static short stepDb(int step) {
        double v = Math.min(30.0, step / 8.0);
        int i = (int) Math.floor(v);
        if (i >= 30) return 0;
        return (short) Math.round(VOLUME_DB[i] + (VOLUME_DB[i + 1] - VOLUME_DB[i]) * (v - i));
    }

    static void bapStatus(int dev, int fkt) {
        byte[] d;
        switch (fkt) {
            case FBLOCK_AVAILABILITY: case BAP_FSG_OPERATION_STATE: d = new byte[]{0}; break;
            case BAP_FSG_SETUP: d = new byte[]{0, 0}; break;   // two bytes (the unit reads them, uses neither)
            case CURRENT_VOLUME: d = bapVolume.clone(); break;
            default: return;
        }
        byte[] s = d;
        REPLIES.execute(() -> reply(dev, BAP_AMP, BAP_AMP_INST, fkt, OP_STATUS, s));
    }

    /** A reply of the CD player (from mediaserver). */
    static void cdReply(int fkt, int op, byte[] data) {
        REPLIES.execute(() -> reply(cdDevice, CD_PLAYER, CD_INST, fkt, (byte) op, data));
    }

    /** The device id the DVD player's messages were sent with (its replies carry it). */
    static volatile int dvdDevice;

    /** A reply of the DVD player (from mediaserver: function, op type, data). */
    static void dvdReply(int fkt, int op, byte[] data) {
        REPLIES.execute(() -> reply(dvdDevice, DVD_PLAYER, DVD_INST, fkt, (byte) op, data));
    }

    /** A device's message to the unit, as the native stack delivers it (receiveMsgFromNative). */
    static void reply(int dev, int fblock, int inst, int fkt, byte op, byte[] data) {
        try {
            Method m = wrapper().getDeclaredMethod("receiveMsgFromNative", int.class, byte.class, byte.class, int.class,
                                                   byte.class, int.class, byte[].class);
            m.setAccessible(true);
            m.invoke(null, dev, (byte) fblock, (byte) inst, fkt, op, data.length, data);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: MOST reply", "failed: " + c);
        }
    }

    /** The network up, then each of the car's function blocks available. */
    static void up() {
        try {
            if (instance() == null) { Agent.note("host: MOST", "no network wrapper"); return; }
            List<int[]> shadows = shadows();
            Method config = wrapper().getDeclaredMethod("receiveConfigStatus", boolean.class);
            config.setAccessible(true);
            config.invoke(null, true);
            Method status = wrapper().getDeclaredMethod("receiveFBlockStatus", byte.class, byte.class, boolean.class, short.class);
            status.setAccessible(true);
            List<String> up = new ArrayList<>();
            for (int[] fb : shadows) {
                boolean amp = fb[0] == RADIO_AMPLIFIER && (fb[1] >= FIRST_SINK || fb[1] == ROUTER);
                boolean dvd = fb[0] == DVD_PLAYER && fb[1] == DVD_INST;
                boolean beeper = fb[0] == BEEPER && fb[1] == BEEPER_INST;
                boolean cd = fb[0] == CD_PLAYER && fb[1] == CD_INST
                             || fb[0] == BAP_AMP && fb[1] == BAP_AMP_INST && "dynaudio".equals(HostMenu.SETTINGS.getProperty("amp"));
                if (!amp && !dvd && !beeper && !cd && !Car.handles(fb[0], fb[1]) && !Phone.handles(fb[0], fb[1])
                    && !Cluster.handles(fb[0], fb[1]) && !Tuner.handles(fb[0], fb[1])) continue;
                status.invoke(null, (byte) fb[0], (byte) fb[1], true, (short) 1);
                up.add(Integer.toHexString(fb[0]) + "." + Integer.toHexString(fb[1]));
            }
            Agent.note("host: MOST", "network up; function blocks available: " + up);
            Phone.start();
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: MOST", "failed: " + c);
        }
    }
}
