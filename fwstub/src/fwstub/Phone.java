// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * The car's phone box: VW's hands-free kit "UHV Premium", which the unit's phone application
 * drives over MOST with BAP (the unit doesn't hold the phone itself: its own Bluetooth chip only
 * gives it a data link for the online search). Two function blocks:
 *
 *   BAP Telephone (0x50, instance 0x10): the box (set-up: hands-free profile, one user), the
 *     connected phone as its user (UserList, ActiveUser), the network (registration, provider,
 *     signal), the calls (CallState: seven calls, each a state and a type; CallInfo: their names
 *     and numbers) and the methods (DialNumber, HangupCall, AcceptCall, ...);
 *   BAP Phonebook (0x51, instance 0x10): the phone's contacts (PbState, then the unit reads the
 *     Phonebook array into its own store) and the call lists (missed, received, dialled).
 *
 * The phone is the PC's: phoneserver (127.0.0.1:4740) connects to it over Bluetooth (the
 * hands-free profile for the calls, the phonebook profile for the contacts) and tells the box
 * what the phone says; the unit's requests go to it as commands. Coded with Coding: Phone.
 *
 * BAP on MOST: a status is OpType 12 (an error 15); Get 1, SetGet / StartResult 2. A string is
 * its coding (2 UTF-8), the bytes and a 0. An array request is [mode, start (word), count
 * (word)]; its status [mode, start, count, 1 (the elements follow), elements]: the mode's bit 6
 * puts each element's position (a word) in front of it, its low bits choose the record layout.
 */
final class Phone {
    private Phone() {}

    static final int PHONE = 0x50, PBOOK = 0x51, INST = 0x10;
    static final byte OP_STATUS = 0x0C, OP_ERROR = 0x0F;
    static final int NOTIFICATION = 1;
    // both blocks
    static final int FBLOCK_AVAILABILITY = 512, VERSION_CONTROL = 514, DEVICE_SERVICE_SUPPORT = 515, FSG_SETUP = 526,
                     FSG_OPERATION_STATE = 527, MOBILE_SERVICE_SUPPORT = 528;
    // the telephone
    static final int USER_LIST = 529, ACTIVE_USER = 530, REGISTER_STATE = 531, LOCK_STATE = 532, PHONE_ENABLE = 533,
                     NETWORK_PROVIDER = 534, SIGNAL_QUALITY = 535, NET_INFO = 536, LINE_STATE = 537, CALL_STATE = 538,
                     CALL_INFO = 539, DIAL_NUMBER = 540, HANGUP_CALL = 541, ACCEPT_CALL = 542, CALL_HOLD = 543,
                     RESUME_CALL = 544, HANDSFREE = 545, MICRO_MUTE = 546, RINGTONE_MUTE = 547, SEND_DTMF = 548,
                     KEYPAD = 557, PHONE_ON_OFF = 558, SUPPLEMENTARY_SERVICES = 559, RESTORE_FACTORY_SETTINGS = 560,
                     BT_ADDRESS_UHV = 561, BT_ADDRESS_RNS = 562, BT_PASS_KEY = 563;
    // the phonebook
    static final int MISSED_CALL_INDICATION = 529, MISSED_CALLS = 530, RECEIVED_CALLS = 531, DIALED_NUMBERS = 532,
                     CALLSTACK_DELETE_ALL = 533, PB_STATE = 534, PHONEBOOK = 535, PB_SPELLER = 536, VOICE_MAILBOX = 537,
                     PB_START_DOWNLOAD = 538;

    /** BAP call states (CallState): what the unit's call screens show. */
    static final int CALL_IDLE = 0, CALL_RINGING = 1, CALL_ACTIVE = 2, CALL_DIALING = 3, CALL_HELD = 4;

    static volatile boolean coded = "yes".equals(HostMenu.SETTINGS.getProperty("phone"));
    /** The box's messages in fwstub.log (FWTRACE=phone). */
    static final boolean TRACE = System.getProperty("fwstub.trace", "").contains("phone");
    /** The PC's Bluetooth address (the box's, BTDeviceAddressUHV). */
    static volatile String localAddress = "";

    /** The phone, as phoneserver reports it. */
    static final class Call {
        int state = CALL_IDLE;
        String number = "", name = "";
    }

    static final class Entry {      // a contact or a call list entry
        String name = "";
        String[] numbers = new String[0];
        int[] types = new int[0];
        String when = "";           // yyyymmddhhmmss (call lists)
    }

    static volatile boolean connected = false;
    static volatile String phoneName = "", phoneAddress = "", operator = "";
    static volatile int signal = 0, registered = 0;
    static final Call[] CALLS = new Call[7];
    static { for (int i = 0; i < CALLS.length; i++) CALLS[i] = new Call(); }
    static volatile List<Entry> contacts = new ArrayList<>();
    static volatile int pbState = 0;   // 0 none, 1 loading, 2 loaded
    static final Map<Integer, List<Entry>> LISTS = new HashMap<>();   // MISSED_CALLS / RECEIVED_CALLS / DIALED_NUMBERS
    static { LISTS.put(MISSED_CALLS, new ArrayList<>()); LISTS.put(RECEIVED_CALLS, new ArrayList<>()); LISTS.put(DIALED_NUMBERS, new ArrayList<>()); }
    static volatile int missedNew = 0;
    static volatile boolean handsFree = true, microMute = false, ringtoneMute = false;

    static final Map<Integer, Integer> DEVICES = new HashMap<>();   // function block -> the unit's device id

    static boolean handles(int fblock, int inst) {
        return coded && inst == INST && (fblock == PHONE || fblock == PBOOK);
    }

    /** A message of the unit to the box. */
    static boolean send(int dev, int fblock, int inst, int fkt, int op, byte[] data) {
        DEVICES.put(fblock, dev);
        if (TRACE) Agent.note("host: phone", "unit -> " + Integer.toHexString(fblock) + " " + fkt + " op " + op + " " + hex(data));
        if (fkt == NOTIFICATION) {           // [0 SetAll | 1 SetFunction, address, functions...]
            if (op == 0 && data != null && data.length > 0) {
                if (data[0] == 0) for (int f : functions(fblock)) status(fblock, f, null);
                else for (int i = 3; i + 1 < data.length; i += 2) status(fblock, ((data[i] & 0xFF) << 8) | (data[i + 1] & 0xFF), null);
            }
            return true;
        }
        if (op == 1) { status(fblock, fkt, data); return true; }
        if (op == 0 || op == 2) {
            if (fblock == PHONE) phoneMethod(fkt, data == null ? new byte[0] : data);
            else pbookMethod(fkt, data == null ? new byte[0] : data);
        }
        return true;
    }

    static void phoneMethod(int fkt, byte[] d) {
        switch (fkt) {
            case DIAL_NUMBER: {
                String number = string(d, 0);
                command("dial " + number);
                confirm(PHONE, fkt);
                break;
            }
            case HANGUP_CALL: command("hangup"); confirm(PHONE, fkt); break;
            case ACCEPT_CALL: command("answer"); confirm(PHONE, fkt); break;
            case CALL_HOLD: command("hold"); confirm(PHONE, fkt); break;
            case RESUME_CALL: command("resume"); confirm(PHONE, fkt); break;
            case SEND_DTMF: command("dtmf " + string(d, 0)); confirm(PHONE, fkt); break;
            case HANDSFREE: if (d.length > 0) handsFree = d[0] != 0; status(PHONE, fkt, null); break;
            case MICRO_MUTE: if (d.length > 0) { microMute = d[0] != 0; command("mute " + (microMute ? 1 : 0)); } status(PHONE, fkt, null); break;
            case RINGTONE_MUTE: if (d.length > 0) ringtoneMute = d[0] != 0; status(PHONE, fkt, null); break;
            case PHONE_ENABLE: case PHONE_ON_OFF: case RESTORE_FACTORY_SETTINGS: confirm(PHONE, fkt); break;
            case BT_ADDRESS_RNS: case BT_PASS_KEY: reply(PHONE, fkt, OP_STATUS, str(string(d, 0))); break;
            case SUPPLEMENTARY_SERVICES: status(PHONE, fkt, null); break;
            default: Agent.note("host: phone", "unit asks " + fkt + " (not supported) " + hex(d)); break;
        }
    }

    static void pbookMethod(int fkt, byte[] d) {
        switch (fkt) {
            case PB_START_DOWNLOAD: command("phonebook"); confirm(PBOOK, fkt); break;
            case MISSED_CALL_INDICATION: missedNew = 0; status(PBOOK, fkt, null); break;
            case CALLSTACK_DELETE_ALL: confirm(PBOOK, fkt); break;
            case MISSED_CALLS: case RECEIVED_CALLS: case DIALED_NUMBERS: status(PBOOK, fkt, d); break;
            default: Agent.note("host: phone", "unit asks phonebook " + fkt + " (not supported) " + hex(d)); break;
        }
    }

    static int[] functions(int fblock) {
        if (fblock == PHONE)
            return new int[]{FBLOCK_AVAILABILITY, VERSION_CONTROL, DEVICE_SERVICE_SUPPORT, FSG_SETUP, FSG_OPERATION_STATE,
                             MOBILE_SERVICE_SUPPORT, ACTIVE_USER, REGISTER_STATE, LOCK_STATE, NETWORK_PROVIDER, SIGNAL_QUALITY,
                             NET_INFO, LINE_STATE, CALL_STATE, HANDSFREE, MICRO_MUTE, RINGTONE_MUTE, KEYPAD};
        return new int[]{FBLOCK_AVAILABILITY, VERSION_CONTROL, DEVICE_SERVICE_SUPPORT, FSG_SETUP, FSG_OPERATION_STATE,
                         MOBILE_SERVICE_SUPPORT, MISSED_CALL_INDICATION, PB_STATE, VOICE_MAILBOX};
    }

    /** The functions the box supports (DeviceServiceSupport: function n is bit 7 - n % 8 of byte
     *  n / 8, n = the MOST function - 512) and those the connected phone supports
     *  (MobileServiceSupport: bit n % 8). */
    static byte[] functionList(int[] fkts, int bytes, boolean mobile) {
        byte[] b = new byte[bytes];
        for (int f : fkts) {
            int n = f - 512;
            if (n < 0 || n / 8 >= bytes) continue;
            b[n / 8] |= mobile ? (1 << (n % 8)) : (0x80 >> (n % 8));
        }
        return b;
    }

    static final int[] PHONE_FUNCTIONS = {513, 514, 515, 516, FSG_SETUP, FSG_OPERATION_STATE, MOBILE_SERVICE_SUPPORT, USER_LIST,
        ACTIVE_USER, REGISTER_STATE, LOCK_STATE, PHONE_ENABLE, NETWORK_PROVIDER, SIGNAL_QUALITY, NET_INFO, LINE_STATE, CALL_STATE,
        CALL_INFO, DIAL_NUMBER, HANGUP_CALL, ACCEPT_CALL, CALL_HOLD, RESUME_CALL, HANDSFREE, MICRO_MUTE, RINGTONE_MUTE, SEND_DTMF,
        PHONE_ON_OFF};
    static final int[] PBOOK_FUNCTIONS = {513, 514, 515, 516, FSG_SETUP, FSG_OPERATION_STATE, MOBILE_SERVICE_SUPPORT,
        MISSED_CALL_INDICATION, MISSED_CALLS, RECEIVED_CALLS, DIALED_NUMBERS, PB_STATE, PHONEBOOK, PB_START_DOWNLOAD};

    /** A function's status (req: an array request's [mode, start, count]). */
    static void status(int fblock, int fkt, byte[] req) {
        byte[] d = fblock == PHONE ? phoneStatus(fkt, req) : pbookStatus(fkt, req);
        if (d != null) reply(fblock, fkt, OP_STATUS, d);
    }

    static byte[] phoneStatus(int fkt, byte[] req) {
        switch (fkt) {
            case FBLOCK_AVAILABILITY: return new byte[]{0};
            case VERSION_CONTROL: return new byte[]{3, 0, 0, 0, 1, 0};
            case DEVICE_SERVICE_SUPPORT: return functionList(PHONE_FUNCTIONS, 7, false);
            case MOBILE_SERVICE_SUPPORT: return connected ? functionList(PHONE_FUNCTIONS, 7, true) : new byte[7];
            // hands-free profile, the connection (3 Bluetooth hands-free, 0 none), one user, UHV Premium
            case FSG_SETUP: return new byte[]{4, (byte) (connected ? 3 : 0), 1, 1};
            // the box's state, as the unit's phone screens read it: 4 ready (a phone connected),
            // 7 no phone (0 would be the box starting, 1 broken, 2/3/5 off)
            case FSG_OPERATION_STATE: return new byte[]{(byte) (connected ? 4 : 7)};
            case ACTIVE_USER: return connected ? cat(str(phoneAddress), str(phoneAddress), str(phoneName)) : cat(str(""), str(""), str(""));
            case USER_LIST: {
                List<byte[]> el = new ArrayList<>();
                if (connected) el.add(cat(str(phoneAddress), str(phoneAddress), str(phoneName)));
                return array(req, el, false);
            }
            case REGISTER_STATE: return new byte[]{(byte) (connected ? registered : 0)};
            case LOCK_STATE: return new byte[]{(byte) (connected ? 0 : 3)};
            case NETWORK_PROVIDER: return str(connected ? operator : "");
            // a percentage (the unit's five bars: 10, 30, 50, 70, 90 and up); the phone's 0..5
            case SIGNAL_QUALITY: return new byte[]{(byte) (connected ? new int[]{0, 20, 40, 60, 80, 95}[Math.max(0, Math.min(5, signal))] : 0)};
            case NET_INFO: return new byte[]{0};
            case LINE_STATE: return new byte[]{(byte) (connected ? 0 : 1)};
            case CALL_STATE: {
                byte[] b = new byte[15];
                synchronized (CALLS) { for (int i = 0; i < 7; i++) b[2 * i] = (byte) CALLS[i].state; }
                return b;
            }
            case CALL_INFO: {
                List<byte[]> el = new ArrayList<>();
                int layout = req != null && req.length > 0 ? req[0] & 0x0F : 0;
                synchronized (CALLS) {
                    for (Call c : CALLS) el.add(layout == 1 ? str(c.name) : cat(str(c.name), str(c.number)));
                }
                return array(req, el, false);
            }
            case HANDSFREE: return new byte[]{(byte) (handsFree ? 1 : 0)};
            case MICRO_MUTE: return new byte[]{(byte) (microMute ? 1 : 0)};
            case RINGTONE_MUTE: return new byte[]{(byte) (ringtoneMute ? 1 : 0)};
            case KEYPAD: return new byte[]{0};
            case BT_ADDRESS_UHV: return str(localAddress);
            case SUPPLEMENTARY_SERVICES:
                return cat(new byte[]{0}, str(""), str("RNS510 Host"), new byte[]{0, 0, 0, 0, 0, 0}, str(""), new byte[]{0, 0, 0, 0});
            default: return null;
        }
    }

    static byte[] pbookStatus(int fkt, byte[] req) {
        switch (fkt) {
            case FBLOCK_AVAILABILITY: return new byte[]{0};
            case VERSION_CONTROL: return new byte[]{3, 0, 0, 0, 1, 0};
            case DEVICE_SERVICE_SUPPORT: return functionList(PBOOK_FUNCTIONS, 6, false);
            case MOBILE_SERVICE_SUPPORT: return connected ? functionList(PBOOK_FUNCTIONS, 6, true) : new byte[6];
            case FSG_SETUP: return new byte[]{2};          // the largest phonebook
            case FSG_OPERATION_STATE: return new byte[]{0};
            case MISSED_CALL_INDICATION: return new byte[]{0, (byte) missedNew, 0, (byte) LISTS.get(MISSED_CALLS).size()};
            case PB_STATE: {
                int n = contacts.size();
                return new byte[]{(byte) (connected ? pbState : 0), (byte) (n >> 8), (byte) n};
            }
            case VOICE_MAILBOX: return str("");
            case PHONEBOOK: {
                int layout = req != null && req.length > 0 ? req[0] & 0x0F : 0;
                List<byte[]> el = new ArrayList<>();
                for (Entry e : contacts) {
                    ByteArrayOutputStream b = new ByteArrayOutputStream();
                    b.writeBytes(str(e.name));
                    b.write(0);                                  // no voice tag
                    b.write(e.numbers.length);
                    for (int i = 0; i < e.numbers.length; i++) {
                        if (layout == 0) b.writeBytes(str(e.numbers[i]));
                        if (layout == 0 || layout == 3) { b.write(0); b.write(e.types[i]); }
                    }
                    el.add(b.toByteArray());
                }
                return array(req, el, true);   // the phonebook engine reads its next start from the positions
            }
            case MISSED_CALLS: case RECEIVED_CALLS: case DIALED_NUMBERS: {
                int layout = req != null && req.length > 0 ? req[0] & 0x0F : 0;
                List<byte[]> el = new ArrayList<>();
                for (Entry e : LISTS.get(fkt)) {
                    String num = e.numbers.length > 0 ? e.numbers[0] : "";
                    byte[] t = when(e.when);
                    if (layout == 0) el.add(cat(str(e.name), new byte[]{0}, str(num), t));
                    else if (layout == 1) el.add(cat(str(e.name), new byte[]{0}));
                    else el.add(cat(str(num), t));
                }
                return array(req, el, false);
            }
            default: return null;
        }
    }

    /** yyyymmddhhmmss -> day, month, year (from 2000), hour, minute, second. */
    static byte[] when(String w) {
        try {
            return new byte[]{(byte) Integer.parseInt(w.substring(6, 8)), (byte) Integer.parseInt(w.substring(4, 6)),
                              (byte) (Integer.parseInt(w.substring(0, 4)) - 2000), (byte) Integer.parseInt(w.substring(8, 10)),
                              (byte) Integer.parseInt(w.substring(10, 12)), (byte) Integer.parseInt(w.substring(12, 14))};
        } catch (Exception e) {
            return new byte[6];
        }
    }

    /**
     * An array's status: [mode, start, count, 1, elements (each with its position if the mode asks, or if
     * withPos)]. Mode bit 0x10 (shift): the elements after start; 0x20: backwards; 0x40: positions.
     */
    static byte[] array(byte[] req, List<byte[]> all, boolean withPos) {
        int mode = req != null && req.length > 0 ? req[0] & 0xFF : 0;
        int start = req != null && req.length >= 3 ? ((req[1] & 0xFF) << 8) | (req[2] & 0xFF) : 0;
        int count = req != null && req.length >= 5 ? ((req[3] & 0xFF) << 8) | (req[4] & 0xFF) : all.size();
        if (withPos) mode |= 0x40;
        boolean pos = (mode & 0x40) != 0, backwards = (mode & 0x20) != 0;
        int first = (mode & 0x10) == 0 ? start : backwards ? start - 1 : start + 1;
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        int n = 0;
        ByteArrayOutputStream el = new ByteArrayOutputStream();
        for (int k = 0; k < count; k++) {
            int i = backwards ? first - k : first + k;
            if (i < 0 || i >= all.size()) break;
            if (pos) { el.write(i >> 8); el.write(i); }
            el.writeBytes(all.get(i));
            n++;
        }
        b.write(mode);
        b.write(start >> 8); b.write(start);
        b.write(n >> 8); b.write(n);
        b.write(1);
        b.writeBytes(el.toByteArray());
        return b.toByteArray();
    }

    /** An array changed: [mode, start, count, 0]; the unit then reads it again. */
    static void changed(int fblock, int fkt, int count) {
        reply(fblock, fkt, OP_STATUS, new byte[]{0, 0, 0, (byte) (count >> 8), (byte) count, 0});
    }

    static void confirm(int fblock, int fkt) { reply(fblock, fkt, OP_STATUS, new byte[0]); }

    static void reply(int fblock, int fkt, byte op, byte[] d) {
        Integer dev = DEVICES.get(fblock);
        if (dev == null) return;
        if (TRACE) Agent.note("host: phone", "box -> " + Integer.toHexString(fblock) + " " + fkt + " op " + op + " " + hex(d));
        Most.REPLIES.execute(() -> Most.reply(dev, fblock, INST, fkt, op, d));
    }

    static byte[] str(String s) {
        byte[] u = (s == null ? "" : s).getBytes(StandardCharsets.UTF_8);
        byte[] b = new byte[u.length + 2];
        b[0] = 2;
        System.arraycopy(u, 0, b, 1, u.length);
        return b;
    }

    /** The string at d[off] (its coding byte, the bytes, a 0). */
    static String string(byte[] d, int off) {
        if (d.length <= off) return "";
        int end = off + 1;
        while (end < d.length && d[end] != 0) end++;
        return new String(d, off + 1, end - off - 1, d[off] == 1 ? StandardCharsets.ISO_8859_1 : StandardCharsets.UTF_8);
    }

    static byte[] cat(byte[]... parts) {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        for (byte[] p : parts) b.writeBytes(p);
        return b.toByteArray();
    }

    static String hex(byte[] d) {
        StringBuilder h = new StringBuilder();
        for (int i = 0; d != null && i < d.length; i++) h.append(String.format("%02x", d[i]));
        return h.toString();
    }

    // ---- phoneserver: the phone over the PC's Bluetooth

    static final int PORT = 4740;
    static Socket socket;
    static OutputStream out;

    static synchronized boolean command(String line) {
        try {
            if (socket == null || socket.isClosed()) connect();
            out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            return true;
        } catch (Exception e) {
            Agent.note("host: phone server", "can't send '" + line + "': " + e);
            socket = null;
            return false;
        }
    }

    static void connect() throws Exception {
        socket = new Socket("127.0.0.1", PORT);
        socket.setTcpNoDelay(true);
        out = socket.getOutputStream();
        Socket s = socket;
        Thread t = new Thread(() -> read(s), "fwstub host: phone server");
        t.setDaemon(true);
        t.start();
        Agent.note("host: phone server", "connected on 127.0.0.1:" + PORT);
    }

    /** The box starts: phoneserver is asked to connect the coded phone. */
    static void start() {
        if (!coded) return;
        String addr = HostMenu.SETTINGS.getProperty("phoneaddress", "");
        command(addr.isEmpty() ? "hello" : "connect " + addr);
    }

    static void read(Socket s) {
        List<Entry> book = new ArrayList<>();
        try (BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8))) {
            for (String line; (line = in.readLine()) != null; ) {
                try {
                    event(line, book);
                } catch (Exception e) {
                    Agent.note("host: phone server", "bad line '" + line + "': " + e);
                }
            }
        } catch (Exception e) {
            Agent.note("host: phone server", "connection ended: " + e);
        }
    }

    /**
     * A line of phoneserver:
     *   phone connected <address>\t<name> | phone disconnected
     *   network <registered 0/1/5> <signal 0..5>\t<operator>
     *   call <index> <state>\t<number>\t<name>    (a call's state; idle ends it)
     *   contact <name>\t<number>,<type>\t...      (the phonebook, ended by "contacts <state>")
     *   history <missed|received|dialled>\t<name>\t<number>\t<when>   (ended by "history end")
     *   devices ... / device ... / passkey ...    (for the host's phone menu)
     */
    static void event(String line, List<Entry> book) {
        String[] t = line.split("\t", -1);
        String[] w = t[0].split(" ");
        switch (w[0]) {
            case "phone": {
                if (w.length > 1 && w[1].equals("connecting")) { PhoneMenu.event(line); break; }
                boolean c = w.length > 1 && w[1].equals("connected");
                connected = c;
                if (c) {
                    phoneAddress = w.length > 2 ? w[2] : "";
                    phoneName = t.length > 1 ? t[1] : phoneAddress;
                } else {
                    synchronized (CALLS) { for (Call k : CALLS) { k.state = CALL_IDLE; k.number = ""; k.name = ""; } }
                    contacts = new ArrayList<>();
                    pbState = 0;
                }
                Agent.note("host: phone", c ? "connected: " + phoneName + " (" + phoneAddress + ")" : "no phone connected");
                for (int f : new int[]{FSG_SETUP, FSG_OPERATION_STATE, MOBILE_SERVICE_SUPPORT, ACTIVE_USER, LOCK_STATE, REGISTER_STATE, NETWORK_PROVIDER,
                                       SIGNAL_QUALITY, LINE_STATE, CALL_STATE})
                    status(PHONE, f, null);
                changed(PHONE, USER_LIST, connected ? 1 : 0);
                status(PBOOK, MOBILE_SERVICE_SUPPORT, null);
                status(PBOOK, PB_STATE, null);
                PhoneMenu.phoneChanged();
                break;
            }
            case "network": {
                registered = Integer.parseInt(w[1]);
                signal = Integer.parseInt(w[2]);
                String op = t.length > 1 ? t[1] : "";
                boolean opChanged = !op.equals(operator);
                operator = op;
                status(PHONE, REGISTER_STATE, null);
                status(PHONE, SIGNAL_QUALITY, null);
                if (opChanged) status(PHONE, NETWORK_PROVIDER, null);
                break;
            }
            case "call": {
                int i = Integer.parseInt(w[1]), st = Integer.parseInt(w[2]);
                if (i < 0 || i >= 7) break;
                synchronized (CALLS) {
                    Call c = CALLS[i];
                    c.state = st;
                    c.number = t.length > 1 ? t[1] : "";
                    c.name = t.length > 2 ? t[2] : "";
                    if (st == CALL_IDLE) { c.number = ""; c.name = ""; }
                }
                changed(PHONE, CALL_INFO, 7);
                status(PHONE, CALL_STATE, null);
                break;
            }
            case "contact": {
                Entry e = new Entry();
                e.name = t.length > 1 ? t[1] : "";
                int n = Math.max(0, t.length - 2);
                e.numbers = new String[n];
                e.types = new int[n];
                for (int k = 0; k < n; k++) {
                    String[] nt = t[k + 2].split(",");
                    e.numbers[k] = nt[0];
                    e.types[k] = nt.length > 1 ? Integer.parseInt(nt[1]) : 0;
                }
                book.add(e);
                break;
            }
            case "contacts": {              // contacts loading | contacts loaded
                if (w.length > 1 && w[1].equals("loaded")) {
                    contacts = new ArrayList<>(book);
                    book.clear();
                    // in name order, as the box gives them (the phone sends them in its own storage order)
                    java.text.Collator order = java.text.Collator.getInstance();
                    contacts.sort((a, b2) -> order.compare(a.name, b2.name));
                    pbState = 2;
                    Agent.note("host: phone", "phonebook: " + contacts.size() + " contacts");
                } else {
                    book.clear();
                    pbState = 1;
                }
                status(PBOOK, PB_STATE, null);
                // The whole list changed (start 0, count 0xFFFF): the unit's phonebook engine waits for this
                // after the state goes to loaded before it reads the entries (CPBEngine, DOWNL_TEL2ASG).
                if (pbState == 2) changed(PBOOK, PHONEBOOK, 0xFFFF);
                break;
            }
            case "history": {
                if (t.length >= 4) {
                    int list = t[1].equals("missed") ? MISSED_CALLS : t[1].equals("received") ? RECEIVED_CALLS : DIALED_NUMBERS;
                    Entry e = new Entry();
                    e.name = t[2];
                    e.numbers = new String[]{t[3]};
                    e.types = new int[]{0};
                    e.when = t.length > 4 ? t[4] : "";
                    synchronized (LISTS) { LISTS.get(list).add(e); }
                } else if (w.length > 1 && w[1].equals("clear")) {
                    synchronized (LISTS) { for (List<Entry> l : LISTS.values()) l.clear(); }
                } else if (w.length > 1 && w[1].equals("end")) {
                    for (int f : new int[]{MISSED_CALLS, RECEIVED_CALLS, DIALED_NUMBERS}) changed(PBOOK, f, LISTS.get(f).size());
                    status(PBOOK, MISSED_CALL_INDICATION, null);
                }
                break;
            }
            case "local":
                localAddress = w.length > 1 && !w[1].equals("-") ? w[1] : "";
                break;
            default:                        // devices, errors: for the host's phone menu
                PhoneMenu.event(line);
                break;
        }
    }
}
