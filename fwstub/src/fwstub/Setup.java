// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.regex.Pattern;
import java.util.zip.*;
import jdk.internal.org.objectweb.asm.ClassReader;
import jdk.internal.org.objectweb.asm.Opcodes;
import jdk.internal.org.objectweb.asm.tree.*;

/**
 * Files the host derives from the user's firmware, read from its class files (no decompiling).
 *
 * <p>navproto.txt -- the protocol table for navserver (the navigation engine stand-in). For
 * every request message of the navigation API: its id and class and the response the client's
 * future waits for; "id@handle" rows give a root object's own response where it differs. Then
 * the wire layout of every type and message, from their decode() methods (what the client reads):
 * <pre>
 *   T class class_id super field:code ...   (a type)
 *   M class message_id super field:code ... (a message; fields after the header)
 *   E enum NAME=id ...
 *   P port_type interface functional correction   (a service's versions, checked on connect)
 * </pre>
 * codes: i l s b h y f d (int, long, string, boolean, short, byte, float, double), e&lt;enum&gt;
 * (enum id), o&lt;type&gt; (is-null flag, long class id, fields), O&lt;type&gt; (fields only),
 * a&lt;element code&gt; (is-null flag, int count, elements).
 *
 * <p>AHA_controls.csv -- the AHA bundle's control list. AHAControls.createControls() reads it
 * from the JVM's working directory (on the unit: its flash, not the firmware image), one control
 * per line, "&lt;type&gt;,AHA_&lt;Group&gt;_&lt;Name&gt;,&lt;value&gt;". Without it every AHA_*
 * control the screens use is missing and their rules stop at the first one. It lists every AHA_*
 * control the screen rules (vdo/rns/ui/*Rules) name, typed by the handler they cast it to (or
 * boolean when they react to its _True / _False), leaving out the ones the bundle builds itself
 * (vdo/rns/app/aha/std/AHA_*).
 *
 * <pre>java --add-exports java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED
 *      --add-exports java.base/jdk.internal.org.objectweb.asm.tree=ALL-UNNAMED
 *      -cp fwstub.jar fwstub.Setup &lt;firmware root&gt; &lt;navproto.txt&gt; &lt;AHA_controls.csv&gt;</pre>
 */
public final class Setup {
    private Setup() {}

    static final String CODEC = "vdo/nav/cfc/io/CodecReader";
    static final String VOID = "vdo.nav.cfc.messaging.msg.MsgResultVoid";
    static final Map<String, String> READ_CODE = Map.ofEntries(
            Map.entry("readInt", "i"), Map.entry("readLong", "l"), Map.entry("readString", "s"),
            Map.entry("readEntity", "s"), Map.entry("readBoolean", "b"), Map.entry("readShort", "h"),
            Map.entry("readUShort", "h"), Map.entry("readByte", "y"), Map.entry("readUByte", "y"),
            Map.entry("readFloat", "f"), Map.entry("readDouble", "d"), Map.entry("readUTF", "h"));

    /** Every class of every jar under the firmware root, by internal name. */
    final Map<String, ClassNode> classes = new TreeMap<>();

    public static void main(String[] args) throws IOException {
        if (args.length != 3) {
            System.err.println("usage: Setup <firmware root> <navproto.txt> <AHA_controls.csv>");
            System.exit(2);
        }
        Setup s = new Setup();
        s.load(Paths.get(args[0]));
        s.writeProtocol(Paths.get(args[1]));
        s.writeAha(Paths.get(args[2]));
    }

    void load(Path root) throws IOException {
        List<Path> jars = new ArrayList<>();
        try (var walk = Files.walk(root)) {
            walk.filter(p -> p.toString().endsWith(".jar")).sorted().forEach(jars::add);
        }
        for (Path jar : jars) {
            try (ZipInputStream zin = new ZipInputStream(new BufferedInputStream(Files.newInputStream(jar)))) {
                for (ZipEntry e; (e = zin.getNextEntry()) != null; ) {
                    String n = e.getName();
                    if (!n.endsWith(".class") || !(n.startsWith("vdo/nav/") || n.startsWith("vdo/rns/"))) continue;
                    ClassNode cn = new ClassNode();
                    new ClassReader(zin.readAllBytes()).accept(cn, ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
                    classes.putIfAbsent(cn.name, cn);
                }
            }
        }
    }

    static String dot(String internal) { return internal.replace('/', '.'); }
    static String pkg(String internal) { int k = internal.lastIndexOf('/'); return k < 0 ? "" : internal.substring(0, k); }
    static String simple(String internal) { return internal.substring(internal.lastIndexOf('/') + 1); }
    static String field(String name) { return name.startsWith("m_") && name.length() > 2 ? name.substring(2) : name; }

    static MethodNode method(ClassNode cn, String name, String desc) {
        for (MethodNode m : cn.methods) if (m.name.equals(name) && (desc == null || m.desc.equals(desc))) return m;
        return null;
    }

    /** The instructions of a method without labels, line numbers and frames. */
    static List<AbstractInsnNode> code(MethodNode m) {
        List<AbstractInsnNode> out = new ArrayList<>();
        for (AbstractInsnNode n : m.instructions) if (n.getOpcode() >= 0) out.add(n);
        return out;
    }

    static Integer intConst(AbstractInsnNode n) {
        int op = n.getOpcode();
        if (op >= Opcodes.ICONST_M1 && op <= Opcodes.ICONST_5) return op - Opcodes.ICONST_0;
        if (op == Opcodes.BIPUSH || op == Opcodes.SIPUSH) return ((IntInsnNode) n).operand;
        if (n instanceof LdcInsnNode l && l.cst instanceof Integer i) return i;
        return null;
    }

    static Integer staticInt(ClassNode cn, String name) {
        for (FieldNode f : cn.fields)
            if (f.name.equals(name) && (f.access & Opcodes.ACC_STATIC) != 0 && f.value instanceof Integer i) return i;
        return null;
    }

    static boolean call(AbstractInsnNode n, String name) {
        return n instanceof MethodInsnNode m && m.name.equals(name);
    }

    static boolean read(AbstractInsnNode n, String name) {
        return n instanceof MethodInsnNode m && m.owner.equals(CODEC) && m.name.equals(name);
    }

    // ---- navproto.txt ----

    void writeProtocol(Path out) throws IOException {
        Map<String, Integer> messages = new HashMap<>();      // request / response classes of the API -> id
        Map<String, String> futureRsp = new HashMap<>();      // future class -> response class it casts its result to
        Map<String, Integer> roots = new HashMap<>();         // proxy simple name -> its fixed handle
        Map<String, String> pairs = new HashMap<>();          // request class -> future class
        Map<String, List<String[]>> byProxy = new HashMap<>(); // request -> [(proxy simple name, future)]
        for (ClassNode cn : classes.values()) {
            String p = pkg(cn.name);
            if (!p.startsWith("vdo/nav/")) continue;
            boolean api = p.startsWith("vdo/nav/api/");
            if (api && (p.endsWith("/msg") || p.endsWith("/shared/messaging"))) {
                Integer id = staticInt(cn, "ID");
                if (id != null) messages.put(dot(cn.name), id);
            }
            if (api && p.endsWith("/future")) {
                for (MethodNode m : cn.methods) {
                    List<AbstractInsnNode> c = code(m);
                    for (int i = 0; i + 1 < c.size(); i++)
                        if (c.get(i) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.GETFIELD && f.name.equals("resultMsg")
                                && c.get(i + 1) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.CHECKCAST && t.desc.endsWith("Rsp"))
                            futureRsp.putIfAbsent(dot(cn.name), dot(t.desc));
                }
            }
            for (MethodNode m : cn.methods) {
                List<AbstractInsnNode> c = code(m);
                for (int i = 0; i < c.size(); i++) {
                    // root objects: new XProxy(model, N)
                    if (c.get(i) instanceof MethodInsnNode mi && mi.getOpcode() == Opcodes.INVOKESPECIAL && mi.name.equals("<init>")
                            && mi.owner.endsWith("Proxy") && mi.desc.endsWith("I)V") && Type1.argCount(mi.desc) == 2 && i > 0) {
                        Integer n = intConst(c.get(i - 1));
                        if (n != null) roots.put(simple(mi.owner), n);
                    }
                    // proxies: XReq msg = new XReq(); ... requestResponse(msg, new YFuture(...))
                    if (api && p.endsWith("/proxy") && c.get(i) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.NEW && t.desc.endsWith("Req")) {
                        for (int j = i + 1; j < c.size(); j++) {
                            if (c.get(j) instanceof TypeInsnNode t2 && t2.getOpcode() == Opcodes.NEW && t2.desc.endsWith("Req")) break;
                            if (call(c.get(j), "requestResponse")) {
                                // the future: the last object made before the call (its arguments follow it)
                                String future = null;
                                for (int k = j - 1; k > i && future == null; k--)
                                    if (c.get(k) instanceof TypeInsnNode nf && nf.getOpcode() == Opcodes.NEW) future = nf.desc;
                                if (future != null && !future.equals(t.desc)) {
                                    String rq = dot(t.desc), fu = dot(future);
                                    pairs.put(rq, fu);
                                    byProxy.computeIfAbsent(rq, k -> new ArrayList<>()).add(new String[] {simple(cn.name), fu});
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }

        List<String> lines = new ArrayList<>();
        String model = "vdo.nav.cfc.model.msg.";
        // the messaging framework's own model messages (DefaultRequestMessageFactory): begin / end
        // read or update are void calls; registering for an aspect and deregistering return the
        // listener's id (MsgResultInt: the client's ListenerVoidFuture reads it to drop its stub)
        lines.add("8 " + model + "MsgModelBeginRead 17 " + VOID);
        lines.add("9 " + model + "MsgModelBeginUpdate 17 " + VOID);
        lines.add("10 " + model + "MsgModelDeregisterForAspect 20 vdo.nav.cfc.messaging.msg.MsgResultInt");
        lines.add("11 " + model + "MsgModelEndRead 17 " + VOID);
        lines.add("12 " + model + "MsgModelEndUpdate 17 " + VOID);
        lines.add("13 " + model + "MsgModelRegisterForAspect 20 vdo.nav.cfc.messaging.msg.MsgResultInt");
        List<Map.Entry<String, Integer>> reqs = new ArrayList<>();
        for (var e : messages.entrySet()) if (e.getKey().endsWith("Req")) reqs.add(e);
        reqs.sort(Map.Entry.<String, Integer>comparingByValue().thenComparing(Map.Entry.comparingByKey()));
        int unmatched = 0;
        for (var e : reqs) {
            String rq = e.getKey();
            int rid = e.getValue();
            String rsp = rq.substring(0, rq.length() - 3) + "Rsp";       // XReq -> XRsp, same package
            if (!messages.containsKey(rsp)) {
                String fut = pairs.get(rq);
                rsp = fut == null ? null : futureRsp.get(fut);
            }
            if (rsp != null && messages.containsKey(rsp)) {
                lines.add(rid + " " + rq + " " + messages.get(rsp) + " " + rsp);
                for (String[] pf : byProxy.getOrDefault(rq, List.of())) {
                    String alt = futureRsp.get(pf[1]);
                    if (alt != null && !alt.equals(rsp) && messages.containsKey(alt) && roots.containsKey(pf[0]))
                        lines.add(rid + "@" + roots.get(pf[0]) + " " + rq + " " + messages.get(alt) + " " + alt);
                }
            } else {
                // a void call (VoidFuture): any reply with its sequence id completes it;
                // MsgResultVoid (17, header only) is known to every port's response factory
                unmatched++;
                lines.add(rid + " " + rq + " 17 " + VOID);
            }
        }
        List<String> types = schema();
        StringBuilder sb = new StringBuilder();
        sb.append("# request_id[@handle] request response_id response (fwstub.Setup)\n");
        for (String l : lines) sb.append(l).append('\n');
        sb.append("# the wire layout of every type and message (decode()): T name class_id super fields,\n"
                + "# M name message_id super fields, E enum constants\n");
        for (String l : types) sb.append(l).append('\n');
        sb.append("# the services' versions (their PortType constants): P port_type interface functional correction\n");
        for (String l : ports()) sb.append(l).append('\n');
        Files.writeString(out, sb, StandardCharsets.UTF_8);
        System.out.println(messages.size() + " messages, " + reqs.size() + " requests, " + unmatched
                + " answered with MsgResultVoid, " + types.size() + " types -> " + out);
    }

    /** Argument counting for a method descriptor. */
    static final class Type1 {
        static int argCount(String desc) {
            return jdk.internal.org.objectweb.asm.Type.getArgumentTypes(desc).length;
        }
    }

    /** P lines: every port type of the navigation API (vdo/nav/api/<x>/pt/<Name>PortType) with
     *  its INTERFACE_VERSION, FUNCTIONAL_VERSION and CORRECTION_VERSION. */
    List<String> ports() {
        List<String> lines = new ArrayList<>();
        for (ClassNode cn : classes.values()) {
            if (!cn.name.startsWith("vdo/nav/api/") || !pkg(cn.name).endsWith("/pt") || !cn.name.endsWith("PortType")) continue;
            Integer i = staticInt(cn, "INTERFACE_VERSION"), f = staticInt(cn, "FUNCTIONAL_VERSION"), c = staticInt(cn, "CORRECTION_VERSION");
            if (i != null) lines.add("P " + simple(cn.name) + " " + i + " " + (f == null ? 0 : f) + " " + (c == null ? 0 : c));
        }
        return lines;
    }

    /** T / M / E lines for every class of vdo/nav with a decode() or enum constants. */
    List<String> schema() {
        List<String> lines = new ArrayList<>();
        for (ClassNode cn : classes.values()) {
            if (!cn.name.startsWith("vdo/nav/") || cn.name.indexOf('$') >= 0) continue;
            String name = dot(cn.name);
            if (cn.superName != null && simple(cn.superName).startsWith("Enum")) {   // Enum, EnumDescription
                List<String> consts = enumConstants(cn);
                if (!consts.isEmpty()) {
                    lines.add("E " + name + " " + String.join(" ", consts));
                    continue;
                }
            }
            MethodNode decode = method(cn, "decode", "(Ljava/io/InputStream;L" + CODEC + ";)V");
            if (decode == null) continue;
            List<AbstractInsnNode> c = code(decode);
            String sup = "-";
            for (AbstractInsnNode n : c)
                if (n instanceof MethodInsnNode m && m.getOpcode() == Opcodes.INVOKESPECIAL && m.name.equals("decode")) sup = dot(m.owner);
            List<String> fields = new ArrayList<>();
            decodeFields(c, 0, c.size(), fields);
            String fs = fields.isEmpty() ? "-" : String.join(" ", fields);
            Integer mid = staticInt(cn, "ID");
            if (mid != null) {
                lines.add("M " + name + " " + mid + " " + sup + " " + fs);
            } else {
                String cid = "-";
                MethodNode g = method(cn, "getClassId", "()J");
                if (g != null) {
                    List<AbstractInsnNode> gc = code(g);
                    if (gc.size() == 2 && gc.get(0) instanceof LdcInsnNode l && l.cst instanceof Long v) cid = Long.toString(v);
                    else if (gc.size() == 2 && gc.get(0).getOpcode() == Opcodes.LCONST_0) cid = "0";
                    else if (gc.size() == 2 && gc.get(0).getOpcode() == Opcodes.LCONST_1) cid = "1";
                }
                lines.add("T " + name + " " + cid + " " + sup + " " + fs);
            }
        }
        return lines;
    }

    /** NAME=id of every "static final T NAME = new T(id, "...")" in the static initialiser. */
    static List<String> enumConstants(ClassNode cn) {
        List<String> out = new ArrayList<>();
        MethodNode clinit = method(cn, "<clinit>", null);
        if (clinit == null) return out;
        List<AbstractInsnNode> c = code(clinit);
        for (int i = 0; i + 3 < c.size(); i++) {
            if (!(c.get(i) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.NEW && t.desc.equals(cn.name))) continue;
            Integer id = c.get(i + 1).getOpcode() == Opcodes.DUP ? intConst(c.get(i + 2)) : null;
            if (id == null || !(c.get(i + 3) instanceof LdcInsnNode l && l.cst instanceof String)) continue;
            for (int j = i + 4; j < c.size(); j++) {
                if (c.get(j) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.PUTSTATIC) {
                    if (f.owner.equals(cn.name)) out.add(f.name + "=" + id);
                    break;
                }
                if (c.get(j) instanceof TypeInsnNode t2 && t2.getOpcode() == Opcodes.NEW && t2.desc.equals(cn.name)) break;
            }
        }
        return out;
    }

    static int index(List<AbstractInsnNode> c, LabelNode target) {
        for (AbstractInsnNode n = target; n != null; n = n.getNext())
            if (n.getOpcode() >= 0) return c.indexOf(n);
        return c.size();
    }

    /** The first PUTFIELD on "this" at or after i (before end), or -1. */
    static int putfield(List<AbstractInsnNode> c, int i, int end) {
        for (int j = i; j < end; j++) if (c.get(j).getOpcode() == Opcodes.PUTFIELD) return j;
        return -1;
    }

    /** decode() instructions [from, to) as field:code entries. */
    void decodeFields(List<AbstractInsnNode> c, int from, int to, List<String> out) {
        int i = from;
        while (i < to) {
            AbstractInsnNode n = c.get(i);
            // if (!pr.readIsNull(is)) { ... } [else { ... }]
            if (read(n, "readIsNull") && i + 1 < to && c.get(i + 1).getOpcode() == Opcodes.IFNE) {
                int thenEnd = index(c, ((JumpInsnNode) c.get(i + 1)).label), next = thenEnd;
                if (thenEnd > 0 && c.get(thenEnd - 1).getOpcode() == Opcodes.GOTO) {
                    int t = index(c, ((JumpInsnNode) c.get(thenEnd - 1)).label);
                    if (t > thenEnd) { next = t; thenEnd--; }
                }
                nullable(c, i + 2, thenEnd, out);
                i = next;
                continue;
            }
            // a loop outside a nullable block (the target of a later backward jump): skipped
            int back = -1;
            for (int j = i; j < to; j++)
                if (c.get(j) instanceof JumpInsnNode jn && index(c, jn.label) == i) back = j;
            if (back >= 0) { i = back + 1; continue; }
            if (n instanceof MethodInsnNode m) {
                // this.x = (T)Enum.getEnum(T.class, pr.readInt(is))
                if (m.name.equals("getEnum") && i + 2 < to && c.get(i + 1) instanceof TypeInsnNode t
                        && t.getOpcode() == Opcodes.CHECKCAST && c.get(i + 2) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.PUTFIELD) {
                    out.add(field(f.name) + ":e" + dot(t.desc));
                    i += 3;
                    continue;
                }
                if (m.owner.equals(CODEC) && m.name.startsWith("read")) {
                    AbstractInsnNode after = i + 1 < to ? c.get(i + 1) : null;
                    // this.x = pr.readX(is)
                    if (after instanceof FieldInsnNode f && f.getOpcode() == Opcodes.PUTFIELD && READ_CODE.containsKey(m.name)) {
                        out.add(field(f.name) + ":" + READ_CODE.get(m.name));
                        i += 2;
                        continue;
                    }
                    // this.x.setValue(pr.readInt(is))
                    if (m.name.equals("readInt") && after instanceof MethodInsnNode sv && sv.name.equals("setValue") && i >= 3
                            && c.get(i - 3) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.GETFIELD) {
                        out.add(field(f.name) + ":i");
                        i += 2;
                        continue;
                    }
                    // a read of getEnum's argument: handled with getEnum
                    boolean enumArg = false;
                    for (int j = i + 1; j < Math.min(to, i + 3); j++) if (call(c.get(j), "getEnum")) enumArg = true;
                    if (!enumArg) out.add("?:?" + m.name);
                }
                // this.x.decode(is, pr): an embedded object (no is-null flag)
                if (m.name.equals("decode") && m.getOpcode() != Opcodes.INVOKESPECIAL && i >= 3
                        && c.get(i - 3) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.GETFIELD) {
                    String t = embeddedType(c, f.name);
                    out.add(field(f.name) + ":O" + (t == null ? "?" : dot(t)));
                }
            }
            i++;
        }
    }

    /** The type T of "this.x = new T()" in decode(), for an embedded object x. */
    static String embeddedType(List<AbstractInsnNode> c, String name) {
        for (int i = 0; i + 3 < c.size(); i++)
            if (c.get(i) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.NEW && c.get(i + 2) instanceof MethodInsnNode init
                    && init.name.equals("<init>") && init.desc.equals("()V")
                    && c.get(i + 3) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.PUTFIELD && f.name.equals(name))
                return t.desc;
        return null;
    }

    /** The body of "if (!pr.readIsNull(is))": an array or list (a), or an object (o). */
    void nullable(List<AbstractInsnNode> c, int from, int to, List<String> out) {
        for (int i = from; i < to; i++) {
            AbstractInsnNode n = c.get(i);
            boolean array = n.getOpcode() == Opcodes.ANEWARRAY || n.getOpcode() == Opcodes.NEWARRAY;
            boolean list = n instanceof TypeInsnNode t && t.getOpcode() == Opcodes.NEW
                    && (t.desc.equals("java/util/LinkedList") || t.desc.equals("java/util/ArrayList") || t.desc.equals("java/util/Vector"));
            if (array || list) {
                int p = putfield(c, i + 1, to);
                if (p < 0) continue;
                out.add(field(((FieldInsnNode) c.get(p)).name) + ":a" + elementCode(c, p + 1, to));
                return;
            }
        }
        for (int i = from; i + 2 < to; i++)
            if (call(c.get(i), "createObject") && c.get(i + 1) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.CHECKCAST
                    && c.get(i + 2) instanceof FieldInsnNode f && f.getOpcode() == Opcodes.PUTFIELD) {
                out.add(field(f.name) + ":o" + dot(t.desc));
                return;
            }
    }

    /** The code of an array element from the loop that reads it. */
    static String elementCode(List<AbstractInsnNode> c, int from, int to) {
        for (int i = from; i < to; i++)
            if (call(c.get(i), "createObject"))
                for (int j = i + 1; j < to; j++)
                    if (c.get(j) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.CHECKCAST) return "o" + dot(t.desc);
        for (int i = from; i + 1 < to; i++)
            if (call(c.get(i), "getEnum") && c.get(i + 1) instanceof TypeInsnNode t && t.getOpcode() == Opcodes.CHECKCAST)
                return "e" + dot(t.desc);
        for (int i = from; i < to; i++)
            if (c.get(i) instanceof MethodInsnNode m && m.owner.equals(CODEC) && m.name.startsWith("read"))
                return READ_CODE.getOrDefault(m.name, "?");
        return "?";
    }

    // ---- AHA_controls.csv ----

    static final Map<String, String[]> KINDS = Map.of(
            "BooleanControlHandler", new String[] {"BooleanControl", "false"},
            "IntegerControlHandler", new String[] {"IntegerControl", "0"},
            "StringControlHandler", new String[] {"StringControl", ""},
            "ActionControlHandler", new String[] {"ActionControl", ""});
    static final Pattern AHA = Pattern.compile("AHA_\\w+");

    void writeAha(Path out) throws IOException {
        Set<String> built = new HashSet<>();
        Map<String, String[]> kind = new HashMap<>();
        Set<String> named = new TreeSet<>();
        for (ClassNode cn : classes.values()) {
            String p = pkg(cn.name), s = simple(cn.name);
            if (p.equals("vdo/rns/app/aha/std") && s.startsWith("AHA_") && s.indexOf('$') < 0) built.add(s);
            if (!p.equals("vdo/rns/ui") || !s.endsWith("Rules")) continue;
            for (MethodNode m : cn.methods) {
                List<AbstractInsnNode> c = code(m);
                for (int i = 0; i < c.size(); i++) {
                    if (!(c.get(i) instanceof LdcInsnNode l && l.cst instanceof String name && AHA.matcher(name).matches())) continue;
                    if (i + 2 < c.size() && call(c.get(i + 1), "getCommand") && c.get(i + 2) instanceof TypeInsnNode t
                            && t.getOpcode() == Opcodes.CHECKCAST && KINDS.containsKey(simple(t.desc)))
                        kind.put(name, KINDS.get(simple(t.desc)));
                    if (name.endsWith("_True") || name.endsWith("_False")) {
                        String base = name.substring(0, name.lastIndexOf('_'));
                        if (base.length() > 4) {
                            kind.putIfAbsent(base, KINDS.get("BooleanControlHandler"));
                            named.add(base);
                            continue;
                        }
                    }
                    named.add(name);
                }
            }
        }
        StringBuilder sb = new StringBuilder();
        int count = 0;
        for (String name : named) {
            if (built.contains(name) || name.chars().filter(ch -> ch == '_').count() < 2) continue;
            String[] t = kind.getOrDefault(name, KINDS.get("StringControlHandler"));
            sb.append(t[0]).append(',').append(name).append(',').append(t[1]).append('\n');
            count++;
        }
        Files.writeString(out, sb, StandardCharsets.US_ASCII);
        System.out.println(count + " AHA controls -> " + out);
    }
}
