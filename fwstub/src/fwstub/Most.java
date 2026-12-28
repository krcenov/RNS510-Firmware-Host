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
        if (fblock == DVD_PLAYER && inst == DVD_INST) {   // the DVD player: played by mediaserver
            dvdDevice = dev;
            StringBuilder h = new StringBuilder();
            for (int i = 0; data != null && i < data.length; i++) h.append(String.format("%02x", data[i]));
            Playback.send("most " + fkt + " " + op + " " + h);
            return true;
        }
        if (fblock == RADIO_AMPLIFIER && inst == MAIN_SINK && fkt == CHANGE_VOLUME && data != null && data.length >= 2)
            Playback.volume((short) (((data[0] & 0xFF) << 8) | (data[1] & 0xFF)));
        if (fblock == RADIO_AMPLIFIER && inst == ROUTER && fkt == SOURCE_SELECT && op == 0 && data != null) {
            byte[] status = data.clone();
            REPLIES.execute(() -> reply(dev, fblock, inst, SOURCE_SELECT, OP_STATUS, status));
        } else if (fblock == RADIO_AMPLIFIER && inst >= FIRST_SINK && fkt == FADE_IN_OUT && op == 0 && data != null && data.length > 0) {
            byte state = (byte) (data[0] == 1 ? 2 : 0);
            REPLIES.execute(() -> reply(dev, fblock, inst, FADE_INFO, OP_STATUS, new byte[]{state}));
        }
        return true;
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
                if (!amp && !dvd) continue;
                status.invoke(null, (byte) fb[0], (byte) fb[1], true, (short) 1);
                up.add(Integer.toHexString(fb[0]) + "." + Integer.toHexString(fb[1]));
            }
            Agent.note("host: MOST", "network up; function blocks available: " + up);
        } catch (Throwable t) {
            Throwable c = t instanceof java.lang.reflect.InvocationTargetException ? t.getCause() : t;
            Agent.note("host: MOST", "failed: " + c);
        }
    }
}
