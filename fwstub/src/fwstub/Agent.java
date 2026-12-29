// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.io.*;
import java.lang.instrument.*;
import java.security.Policy;
import java.security.ProtectionDomain;
import java.util.*;
import java.util.List;
import jdk.internal.org.objectweb.asm.*;
import jdk.internal.org.objectweb.asm.commons.ClassRemapper;
import jdk.internal.org.objectweb.asm.commons.SimpleRemapper;

/**
 * Stand-ins for the firmware's native code, applied as its classes load:
 * every native method becomes a Java method that returns a neutral value
 * (0, false, null), or blocks if its name starts with "wait" (on the unit
 * those natives block until something happens); calls to System /
 * Runtime.loadLibrary become no-ops. Rules in stubs.txt override single
 * methods: "owner.name(desc) block|default|true".
 */
public class Agent implements ClassFileTransformer {
    static final Map<String, String> RULES = new HashMap<>();
    /** Methods ("pkg.Class.method" prefixes, fwstub.trace, comma separated) that print a TRACE line at each call. */
    static final List<String> TRACE = new ArrayList<>();
    static {
        for (String t : System.getProperty("fwstub.trace", "").split(","))
            if (!t.isBlank()) TRACE.add(t.trim());
    }
    /** Firmware classes that see the real OS: vdo.awt.ImageManager picks the Java 2D image
     *  manager (vdo.awt.JDKImageManager, supplied here) when the system is not VxWorks. */
    static final Set<String> REAL_OS = Set.of("vdo/awt/ImageManager");

    /** Firmware classes whose body is replaced by a Java 2D one from this jar
     *  (fwstub/replace/<name>.bin): their own bodies need WindML's native peers. */
    static final Set<String> REPLACED = Set.of("vdo/awt/GraphicString");

    static byte[] replacement(String name) {
        try (java.io.InputStream in = Agent.class.getResourceAsStream("/fwstub/replace/" + name + ".bin")) {
            return in == null ? null : in.readAllBytes();
        } catch (java.io.IOException e) {
            return null;
        }
    }
    /** The unit's other name for UTF-8, which today's Java doesn't know. */
    static final String UNIT_CHARSET = "utf_8";
    /** PersonalJava names of classes that today's Java has under another name. */
    static final Map<String, String> RENAMES = Map.of(
        "java/awt/peer/ActiveEvent", "java/awt/ActiveEvent");

    public static void premain(String args, Instrumentation inst) throws IOException {
        if (args != null && new File(args).isFile()) {
            try (BufferedReader r = new BufferedReader(new FileReader(args))) {
                for (String l; (l = r.readLine()) != null; ) {
                    l = l.trim();
                    if (l.isEmpty() || l.startsWith("#")) continue;
                    String[] p = l.split("\\s+");
                    if (p.length >= 2) RULES.put(p[0], p[1]);
                }
            }
        }
        inst.addTransformer(new Agent());
        System.getProperties().put("fwhost.bridge", new Host());
        String root = System.getProperty("fwstub.sandbox");
        if (root != null) {                    // the sandbox policy replaces the bootstrap one
            Policy.setPolicy(new SandboxPolicy(root));
            note("sandbox policy", "installed for " + root);
        }
    }

    @Override
    public byte[] transform(Module m, ClassLoader loader, String name, Class<?> cls, ProtectionDomain pd, byte[] b) {
        if (name == null || name.startsWith("java/") || name.startsWith("jdk/") || name.startsWith("sun/") ||
            name.startsWith("fwstub/") || name.startsWith("com/sun/")) return null;
        if (REPLACED.contains(name)) {
            byte[] r = replacement(name);
            note(name.replace('/', '.'), r != null ? "replaced by its Java 2D body" : "replacement missing");
            if (r != null) return r;
        }
        try {
            ClassReader cr = new ClassReader(b);
            final int version = cr.readUnsignedShort(6);   // class file major version
            // the screen rules (vdo/rns/ui/*Rules, no stack map frames): calls on control handlers
            // made null-safe -- see visitMethodInsn
            final boolean rules = name.startsWith("vdo/rns/ui/") && name.endsWith("Rules") && version < 50;
            // font metrics in the unit's fonts -- see visitMethodInsn
            final boolean fonts = !name.startsWith("vdo/awt/") && seesUnitFonts(loader);
            boolean[] changed = {false};
            ClassWriter cw = new ClassWriter(0);
            // PersonalJava classes that are under another name in today's Java
            ClassVisitor out = cw;
            for (String old : RENAMES.keySet()) {
                if (new String(b, java.nio.charset.StandardCharsets.ISO_8859_1).contains(old)) {
                    out = new ClassRemapper(cw, new SimpleRemapper(RENAMES));
                    note(name.replace('/', '.') + " uses " + old, "renamed");
                    break;
                }
            }
            final ClassVisitor target = out;
            final boolean renamed = out != cw;
            List<String> counters = new ArrayList<>();
            cr.accept(new ClassVisitor(Opcodes.ASM9, target) {
                @Override
                public void visitEnd() {
                    for (String f : counters)
                        super.visitField(Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_SYNTHETIC, f, "I", null, null).visitEnd();
                    super.visitEnd();
                }

                @Override
                public jdk.internal.org.objectweb.asm.FieldVisitor visitField(int acc, String fname, String desc, String sig, Object value) {
                    if (UNIT_CHARSET.equals(value)) {   // the constant itself too (see visitLdcInsn)
                        changed[0] = true;
                        value = "UTF-8";
                    }
                    return super.visitField(acc, fname, desc, sig, value);
                }

                @Override
                public MethodVisitor visitMethod(int acc, String mname, String desc, String sig, String[] exc) {
                    if (name.equals(XML_CONFIGURATION) && (mname.equals("getPid") || mname.equals("getProperties")) && version < 50) {
                        changed[0] = true;
                        xmlConfigurationBody(super.visitMethod(acc, mname, desc, sig, exc), mname);
                        return null;
                    }
                    if ((acc & Opcodes.ACC_NATIVE) != 0) {
                        changed[0] = true;
                        MethodVisitor mv = super.visitMethod(acc & ~Opcodes.ACC_NATIVE, mname, desc, sig, exc);
                        String key = name.replace('/', '.') + "." + mname + desc;
                        String rule = RULES.getOrDefault(key, mname.startsWith("wait") ? "block" : "default");
                        emitStub(mv, (acc & Opcodes.ACC_STATIC) != 0, desc, rule, key, name, counters);
                        return null;
                    }
                    MethodVisitor mv = super.visitMethod(acc, mname, desc, sig, exc);
                    String full = name.replace('/', '.') + "." + mname;
                    boolean trace = TRACE.stream().anyMatch(full::startsWith);
                    if (trace) changed[0] = true;
                    final boolean isStatic = (acc & Opcodes.ACC_STATIC) != 0;
                    // SETUP -> Display -> Day / Night: the dimming application writes the choice
                    // (HMIDayNight) and DayNight through a /system/settings node it took at start. The
                    // registry closes its database at the first run-up and opens it again
                    // (RegistryPolicyManager.runUp), so that node's tree is closed and the writes threw
                    // ("The properties tree has been closed"): the choice was lost. Both writes take the
                    // node afresh, and a write that still fails is printed and the setting goes on
                    // (the host derives DayNight from the choice, HostMenu.applyDayNight).
                    final boolean guarded = name.equals("vdo/rns/app/dimming/std/Dimming")
                                            && (mname.equals("storeDayNightToRegistry") || mname.equals("storeHMIDayNightToRegistry"))
                                            && desc.equals("(I)V") && version < 50;
                    final jdk.internal.org.objectweb.asm.Label gStart = new jdk.internal.org.objectweb.asm.Label(),
                                                              gEnd = new jdk.internal.org.objectweb.asm.Label(),
                                                              gHandler = new jdk.internal.org.objectweb.asm.Label();
                    if (guarded) changed[0] = true;
                    // The media player's last-user-mode restore puts back the radio presets
                    // (LumCore.restorePresets) through the handler of the radio's virtual preset
                    // source, which isn't there without a radio: the restore threw for every source
                    // it restored (the CD's included), and choosing the hard disk fell back to the
                    // CD. No preset source: no presets to restore.
                    final boolean noPresets = name.equals("vdo/app/mmp/cus/LumCore") && mname.equals("restorePresets")
                                              && desc.equals("(Ljava/lang/String;)V") && version < 50;
                    if (noPresets) changed[0] = true;
                    // For the same reason the user's settings (LumExtension.loadUserSettings) stopped
                    // at the preset handler, before the sources' handlers got their registry nodes:
                    // the TV's restore then failed on its missing node, and its player never started.
                    // No preset handler: its call is skipped.
                    final boolean noPresetUser = name.equals("vdo/app/mmp/ext/rns/lum/impl/LumExtension") && mname.equals("loadUserSettings")
                                                 && version < 50;
                    final jdk.internal.org.objectweb.asm.Label[] presetSkip = {null};   // pending skip target
                    final boolean[] presetDone = {false};
                    // The phonebook's store (CPBRegisterStorage) keeps the registry node it got first;
                    // the registry's run-up reloads the registry and closes that tree, and every later
                    // write of the phonebook's state failed ("The properties tree has been closed").
                    // It asks the registry each time.
                    final boolean freshPbNode = name.equals("vdo/s2i/pim/pbook/impl/mostbap/nvr/CPBRegisterStorage")
                                                && mname.equals("getPBRegRegNode");
                    if (freshPbNode) changed[0] = true;
                    // The parking screen's car (VWGUICanvasOPS360) follows the parking state only
                    // through change notices. Here its screen is made when it first opens, after the
                    // notice that opened it, so the car stayed hidden the first time. Given its control,
                    // it takes the state as it stands.
                    final boolean opsCanvas = name.equals("vdo/uis/wdg/vw/VWGUICanvasOPS360") && mname.equals("setControl") && version < 50;
                    if (opsCanvas) changed[0] = true;
                    return new MethodVisitor(Opcodes.ASM9, mv) {
                        @Override
                        public void visitInsn(int op) {
                            if (opsCanvas && op == Opcodes.RETURN) {
                                // if (m_control != null) { m_OpsRvcState = ...getOpsRvcStatus(); m_isOpsInRvcDisplayed = ...isOpsInRvcDisplayed(); }
                                String ctl = "vdo/rns/uii/ctrls/OPSControl";
                                jdk.internal.org.objectweb.asm.Label skip = new jdk.internal.org.objectweb.asm.Label();
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitFieldInsn(Opcodes.GETFIELD, name, "m_control", "L" + ctl + ";");
                                super.visitJumpInsn(Opcodes.IFNULL, skip);
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitFieldInsn(Opcodes.GETFIELD, name, "m_control", "L" + ctl + ";");
                                super.visitMethodInsn(Opcodes.INVOKEINTERFACE, ctl, "getOpsRvcStatus", "()I", true);
                                super.visitFieldInsn(Opcodes.PUTFIELD, name, "m_OpsRvcState", "I");
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitFieldInsn(Opcodes.GETFIELD, name, "m_control", "L" + ctl + ";");
                                super.visitMethodInsn(Opcodes.INVOKEINTERFACE, ctl, "isOpsInRvcDisplayed", "()Z", true);
                                super.visitFieldInsn(Opcodes.PUTFIELD, name, "m_isOpsInRvcDisplayed", "Z");
                                super.visitLabel(skip);
                            }
                            if (trace && (op == Opcodes.ARETURN || op == Opcodes.IRETURN)) {
                                // System.err.println("TRACE owner.name -> " + value) on the way out
                                super.visitInsn(Opcodes.DUP);
                                String d = op == Opcodes.ARETURN ? "Ljava/lang/Object;" : Type.getReturnType(desc).getSort() == Type.BOOLEAN ? "Z" : "I";
                                super.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/String", "valueOf", "(" + d + ")Ljava/lang/String;", false);
                                super.visitLdcInsn("TRACE " + full + " -> ");
                                super.visitInsn(Opcodes.SWAP);
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", false);
                                super.visitFieldInsn(Opcodes.GETSTATIC, "java/lang/System", "err", "Ljava/io/PrintStream;");
                                super.visitInsn(Opcodes.SWAP);
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/io/PrintStream", "println", "(Ljava/lang/String;)V", false);
                            }
                            super.visitInsn(op);
                        }
                        boolean screenCalls;   // a getLocationOnScreen() call rewritten (more stack)
                        boolean fontCalls;     // a getFontMetrics() call rewritten
                        boolean serverCalls;   // a ServerSocket bound to the loopback address
                        @Override
                        public void visitCode() {
                            super.visitCode();
                            if (freshPbNode) {   // this.m_regNode = null;
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitInsn(Opcodes.ACONST_NULL);
                                super.visitFieldInsn(Opcodes.PUTFIELD, name, "m_regNode", "Lvdo/bsl/svc/reg/RegistryNode;");
                            }
                            if (noPresets) {   // if (this.m_presetHandler == null) return;
                                jdk.internal.org.objectweb.asm.Label go = new jdk.internal.org.objectweb.asm.Label();
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitFieldInsn(Opcodes.GETFIELD, name, "m_presetHandler",
                                                     "Lvdo/app/mediaplayer/cus/lum/hdlrs/MetaBroadcastSituationHandler;");
                                super.visitJumpInsn(Opcodes.IFNONNULL, go);
                                super.visitInsn(Opcodes.RETURN);
                                super.visitLabel(go);
                            }
                            if (guarded) {
                                super.visitTryCatchBlock(gStart, gEnd, gHandler, "java/lang/Throwable");
                                super.visitLabel(gStart);
                                // this.m_regNodeDayNight = this.m_registry.getSystemRegistry().getNode("/system/settings")
                                String svc = "vdo/bsl/svc/reg/RegistryService", node = "vdo/bsl/svc/reg/RegistryNode";
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitVarInsn(Opcodes.ALOAD, 0);
                                super.visitFieldInsn(Opcodes.GETFIELD, name, "m_registry", "L" + svc + ";");
                                super.visitMethodInsn(Opcodes.INVOKEINTERFACE, svc, "getSystemRegistry", "()L" + node + ";", true);
                                super.visitLdcInsn("/system/settings");
                                super.visitMethodInsn(Opcodes.INVOKEINTERFACE, node, "getNode", "(Ljava/lang/String;)L" + node + ";", true);
                                super.visitFieldInsn(Opcodes.PUTFIELD, name, "m_regNodeDayNight", "L" + node + ";");
                            }
                            if (trace) {      // System.err.println("TRACE owner.name(args...)") at entry
                                super.visitFieldInsn(Opcodes.GETSTATIC, "java/lang/System", "err", "Ljava/io/PrintStream;");
                                super.visitTypeInsn(Opcodes.NEW, "java/lang/StringBuilder");
                                super.visitInsn(Opcodes.DUP);
                                super.visitLdcInsn("TRACE " + full + "(");
                                super.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/StringBuilder", "<init>", "(Ljava/lang/String;)V", false);
                                int slot = isStatic ? 0 : 1;
                                Type[] args = Type.getArgumentTypes(desc);
                                for (int k = 0; k < args.length; k++) {
                                    Type t = args[k];
                                    super.visitVarInsn(t.getOpcode(Opcodes.ILOAD), slot);
                                    String d;
                                    String desc1 = t.getDescriptor();
                                    if (desc1.equals("[I") || desc1.equals("[S") || desc1.equals("[B")) {   // arrays of numbers: their contents
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "java/util/Arrays", "toString", "(" + desc1 + ")Ljava/lang/String;", false);
                                        t = Type.getType(String.class);
                                    }
                                    switch (t.getSort()) {
                                        case Type.BOOLEAN: d = "(Z)"; break;
                                        case Type.CHAR: d = "(C)"; break;
                                        case Type.BYTE: case Type.SHORT: case Type.INT: d = "(I)"; break;
                                        case Type.LONG: d = "(J)"; break;
                                        case Type.FLOAT: d = "(F)"; break;
                                        case Type.DOUBLE: d = "(D)"; break;
                                        default: d = "(Ljava/lang/Object;)";
                                    }
                                    super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/StringBuilder", "append", d + "Ljava/lang/StringBuilder;", false);
                                    super.visitLdcInsn(k + 1 < args.length ? ", " : "");
                                    super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;", false);
                                    slot += t.getSize();
                                }
                                super.visitLdcInsn(")");
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;", false);
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/StringBuilder", "toString", "()Ljava/lang/String;", false);
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/io/PrintStream", "println", "(Ljava/lang/String;)V", false);
                            }
                        }

                        @Override
                        public void visitMaxs(int st, int loc) {
                            if (guarded) {
                                super.visitLabel(gEnd);
                                super.visitLabel(gHandler);
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Throwable", "printStackTrace", "()V", false);
                                super.visitInsn(Opcodes.RETURN);
                            }
                            int more = (rules ? 2 : 0) + (screenCalls ? 5 : 0) + (fontCalls ? 1 : 0) + (guarded ? 3 : 0) + (serverCalls ? 2 : 0) + (opsCanvas ? 2 : 0);
                            super.visitMaxs(Math.max(trace ? 6 : 0, st + more), loc);
                        }

                        @Override
                        public void visitFieldInsn(int op, String owner, String n, String d) {
                            // the unit's file separator: the firmware builds paths with File.separator
                            // and compares them with its own "/" ones (the MP3 source looks for the
                            // SD card's volume as "/root/sda"); Windows takes "/" in paths too
                            if (op == Opcodes.GETSTATIC && owner.equals("java/io/File")) {
                                if (n.equals("separator")) { changed[0] = true; super.visitLdcInsn("/"); return; }
                                if (n.equals("separatorChar")) { changed[0] = true; super.visitIntInsn(Opcodes.BIPUSH, '/'); return; }
                            }
                            if (noPresetUser && op == Opcodes.GETFIELD && n.equals("m_presetHandler") && !presetDone[0]) {
                                // m_presetHandler: null -> past its loadUserSettings call (visitMethodInsn)
                                changed[0] = true;
                                jdk.internal.org.objectweb.asm.Label go = new jdk.internal.org.objectweb.asm.Label();
                                presetSkip[0] = new jdk.internal.org.objectweb.asm.Label();
                                presetDone[0] = true;
                                super.visitFieldInsn(op, owner, n, d);
                                super.visitInsn(Opcodes.DUP);
                                super.visitJumpInsn(Opcodes.IFNONNULL, go);
                                super.visitInsn(Opcodes.POP);
                                super.visitJumpInsn(Opcodes.GOTO, presetSkip[0]);
                                super.visitLabel(go);
                                return;
                            }
                            super.visitFieldInsn(op, owner, n, d);
                        }

                        @Override
                        public void visitLdcInsn(Object v) {
                            if ("service.pid".equals(v) && name.equals("vdo/rio/tools/cm/XMLConfigurationAdminImpl")) {
                                changed[0] = true;   // a factory configuration is found by its XML pid (below)
                                v = XML_PID;
                            }
                            // the cluster manager talks to the car's cluster (ICDDeviceContext) only on
                            // the unit's Java (vendor Wind River); elsewhere it opens its developers'
                            // simulation window, which needs font pictures the unit doesn't have
                            if ("java.vendor".equals(v) && name.equals("vdo/rns/app/icdmgr/std/icdset/toolkit/Environment")) {
                                changed[0] = true;
                                v = "fwstub.java.vendor";
                            }
                            if ("os.name".equals(v) && !REAL_OS.contains(name)) {   // the firmware sees the unit's OS
                                changed[0] = true;
                                v = "fwstub.os.name";
                            }
                            // the unit's Java knew UTF-8 as "utf_8" too (the ID3 decoder's name for
                            // tags in UTF-8); today's doesn't, and those tags' titles were lost
                            if (UNIT_CHARSET.equals(v)) {
                                changed[0] = true;
                                v = "UTF-8";
                            }
                            super.visitLdcInsn(v);
                        }

                        @Override
                        public void visitMethodInsn(int op, String owner, String n, String d, boolean itf) {
                            if (noPresetUser && presetSkip[0] != null && n.equals("loadUserSettings")) {
                                super.visitMethodInsn(op, owner, n, d, itf);
                                super.visitLabel(presetSkip[0]);
                                presetSkip[0] = null;
                                return;
                            }
                            if (n.equals("loadLibrary") && d.equals("(Ljava/lang/String;)V") &&
                                (owner.equals("java/lang/System") || owner.equals("java/lang/Runtime"))) {
                                changed[0] = true;
                                if (owner.equals("java/lang/Runtime")) {          // Runtime.loadLibrary(name): drop both
                                    super.visitInsn(Opcodes.POP);
                                    super.visitInsn(Opcodes.POP);
                                } else {
                                    super.visitInsn(Opcodes.POP);
                                }
                                return;
                            }
                            // the sandbox keeps its own security policy and manager
                            if ((owner.equals("java/security/Policy") && n.equals("setPolicy")) ||
                                (owner.equals("java/lang/System") && n.equals("setSecurityManager"))) {
                                changed[0] = true;
                                note(name.replace('/', '.') + " calls " + owner + "." + n, "skipped");
                                super.visitInsn(Opcodes.POP);
                                return;
                            }
                            // On the unit Java 2D graphics are Wind River objects and the bytecode names
                            // WindGraphics as the owner of plain Graphics methods; here they are java.awt.Graphics.
                            if (owner.equals("com/windriver/awt/windawt/WindGraphics")) {
                                changed[0] = true;
                                owner = "java/awt/Graphics";
                            }
                            // A screen rule calls a control's handler (getCommand("App_Control")): on the
                            // unit every control exists; here an application whose native side is missing
                            // (the radio without a radio source) has not created its controls, the handler
                            // is null, and the rule would stop at that call -- with it the hard key or event
                            // it was passing on. The call is skipped (its default result) and the rule goes on.
                            Type[] a = Type.getArgumentTypes(d);
                            if (rules && op == Opcodes.INVOKEVIRTUAL && owner.endsWith("ControlHandler") &&
                                (a.length == 0 || (a.length == 1 && a[0].getSize() == 1))) {
                                changed[0] = true;
                                jdk.internal.org.objectweb.asm.Label call = new jdk.internal.org.objectweb.asm.Label(),
                                                                    done = new jdk.internal.org.objectweb.asm.Label();
                                if (a.length == 1) super.visitInsn(Opcodes.SWAP);        // handler on top
                                super.visitInsn(Opcodes.DUP);
                                super.visitJumpInsn(Opcodes.IFNONNULL, call);
                                super.visitInsn(Opcodes.POP);                             // the null handler
                                if (a.length == 1) super.visitInsn(Opcodes.POP);          // its argument
                                switch (Type.getReturnType(d).getSort()) {
                                    case Type.VOID: break;
                                    case Type.LONG: super.visitInsn(Opcodes.LCONST_0); break;
                                    case Type.FLOAT: super.visitInsn(Opcodes.FCONST_0); break;
                                    case Type.DOUBLE: super.visitInsn(Opcodes.DCONST_0); break;
                                    case Type.ARRAY: case Type.OBJECT: super.visitInsn(Opcodes.ACONST_NULL); break;
                                    default: super.visitInsn(Opcodes.ICONST_0);
                                }
                                super.visitJumpInsn(Opcodes.GOTO, done);
                                super.visitLabel(call);
                                if (a.length == 1) super.visitInsn(Opcodes.SWAP);        // back: handler, argument
                                super.visitMethodInsn(op, owner, n, d, itf);
                                super.visitLabel(done);
                                return;
                            }
                            // Text width: the firmware lays out labels (BreakMode: what fits, where "..."
                            // goes) with AWT font metrics of its fonts, which Java doesn't have
                            // (vwthesissanssemibold...) and measures in a stand-in font; the text is
                            // drawn in the unit's TrueType font (GraphicString). Labels were cut short
                            // ("Extr...") or ran over their buttons ("Navigation"). The metrics are taken
                            // of the unit's font.
                            if (fonts && n.equals("getFontMetrics") && (op == Opcodes.INVOKEVIRTUAL || op == Opcodes.INVOKEINTERFACE)) {
                                if (d.equals("(Ljava/awt/Font;)Ljava/awt/FontMetrics;")) {
                                    changed[0] = true;
                                    super.visitMethodInsn(Opcodes.INVOKESTATIC, "vdo/awt/GraphicString", "unitFont",
                                                          "(Ljava/awt/Font;)Ljava/awt/Font;", false);
                                } else if (d.equals("()Ljava/awt/FontMetrics;") && owner.equals("java/awt/Graphics")) {
                                    changed[0] = true;
                                    fontCalls = true;
                                    super.visitInsn(Opcodes.DUP);
                                    super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/awt/Graphics", "getFont", "()Ljava/awt/Font;", false);
                                    super.visitMethodInsn(Opcodes.INVOKESTATIC, "vdo/awt/GraphicString", "unitFont",
                                                          "(Ljava/awt/Font;)Ljava/awt/Font;", false);
                                    d = "(Ljava/awt/Font;)Ljava/awt/FontMetrics;";
                                }
                            }
                            // The media application's disc list asks the DVD source whether a disc is in
                            // (CdListController: m_dvdSource.isMediaAvailable()); without a disc source
                            // that source is null and the call threw -- inside the
                            // source manager's "media analysis finished", so the media screens stayed on
                            // "System wird gestartet". No source: no disc.
                            if (version < 50 && name.startsWith("vdo/rns/app/mda/impl/hmi/CdListController") && n.equals("isMediaAvailable")
                                && owner.equals("vdo/rns/app/smg/SourceInterface") && d.equals("()Z")) {
                                changed[0] = true;
                                jdk.internal.org.objectweb.asm.Label call = new jdk.internal.org.objectweb.asm.Label(),
                                                                    done = new jdk.internal.org.objectweb.asm.Label();
                                super.visitInsn(Opcodes.DUP);
                                super.visitJumpInsn(Opcodes.IFNONNULL, call);
                                super.visitInsn(Opcodes.POP);
                                super.visitInsn(Opcodes.ICONST_0);
                                super.visitJumpInsn(Opcodes.GOTO, done);
                                super.visitLabel(call);
                                super.visitMethodInsn(op, owner, n, d, itf);
                                super.visitLabel(done);
                                return;
                            }
                            // Servers: the firmware listens on all addresses (its HTTP server, the telnet
                            // console, the navigation diagnosis ports...); on a PC that opens them to the
                            // network and makes Windows' firewall ask. They listen on the loopback address:
                            // new ServerSocket(port[, backlog]) -> new ServerSocket(port, backlog, loopback).
                            if (op == Opcodes.INVOKESPECIAL && owner.equals("java/net/ServerSocket") && n.equals("<init>")
                                && (d.equals("(I)V") || d.equals("(II)V")) && !name.startsWith("fwstub/")) {
                                changed[0] = true;
                                serverCalls = true;
                                if (d.equals("(I)V")) super.visitIntInsn(Opcodes.BIPUSH, 50);   // the default backlog
                                super.visitMethodInsn(Opcodes.INVOKESTATIC, "java/net/InetAddress", "getLoopbackAddress", "()Ljava/net/InetAddress;", false);
                                super.visitMethodInsn(op, owner, n, "(IILjava/net/InetAddress;)V", itf);
                                return;
                            }
                            // Screen positions: on the unit the HMI's window is the display, so a component's
                            // location on screen is its place in the HMI. Here that window sits inside the
                            // bezel somewhere on the desktop; the map's Extras menu (a drop-down laid out
                            // from its button's location on screen) opened half off the screen. The call
                            // goes to the host (Host.apply), which gives the place in the component's window.
                            if (op == Opcodes.INVOKEVIRTUAL && n.equals("getLocationOnScreen") && d.equals("()Ljava/awt/Point;")
                                && !name.startsWith("fwstub/")) {
                                changed[0] = true;
                                screenCalls = true;
                                // stack: component -> Function, Object[]{key, component} -> Point
                                super.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/System", "getProperties", "()Ljava/util/Properties;", false);
                                super.visitLdcInsn("fwhost.bridge");
                                super.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/util/Properties", "get", "(Ljava/lang/Object;)Ljava/lang/Object;", false);
                                super.visitTypeInsn(Opcodes.CHECKCAST, "java/util/function/Function");
                                super.visitInsn(Opcodes.SWAP);                            // Function, component
                                super.visitInsn(Opcodes.ICONST_2);
                                super.visitTypeInsn(Opcodes.ANEWARRAY, "java/lang/Object");
                                super.visitInsn(Opcodes.DUP_X1);                          // F, arr, c, arr
                                super.visitInsn(Opcodes.SWAP);                            // F, arr, arr, c
                                super.visitInsn(Opcodes.ICONST_1);
                                super.visitInsn(Opcodes.SWAP);                            // F, arr, arr, 1, c
                                super.visitInsn(Opcodes.AASTORE);
                                super.visitInsn(Opcodes.DUP);
                                super.visitInsn(Opcodes.ICONST_0);
                                super.visitLdcInsn(Host.SCREEN_LOCATION);
                                super.visitInsn(Opcodes.AASTORE);
                                super.visitMethodInsn(Opcodes.INVOKEINTERFACE, "java/util/function/Function", "apply", "(Ljava/lang/Object;)Ljava/lang/Object;", true);
                                super.visitTypeInsn(Opcodes.CHECKCAST, "java/awt/Point");
                                return;
                            }
                            super.visitMethodInsn(op, owner, n, d, itf);
                        }
                    };
                }
            }, 0);
            return changed[0] || renamed ? cw.toByteArray() : null;
        } catch (Throwable t) {
            System.err.println("fwstub: cannot transform " + name + ": " + t);
            return null;
        }
    }

    static PrintStream log;
    static void box(MethodVisitor mv, Type t) {
        String[] b;
        switch (t.getSort()) {
            case Type.BOOLEAN: b = new String[]{"java/lang/Boolean", "(Z)Ljava/lang/Boolean;"}; break;
            case Type.CHAR: b = new String[]{"java/lang/Character", "(C)Ljava/lang/Character;"}; break;
            case Type.BYTE: b = new String[]{"java/lang/Byte", "(B)Ljava/lang/Byte;"}; break;
            case Type.SHORT: b = new String[]{"java/lang/Short", "(S)Ljava/lang/Short;"}; break;
            case Type.INT: b = new String[]{"java/lang/Integer", "(I)Ljava/lang/Integer;"}; break;
            case Type.LONG: b = new String[]{"java/lang/Long", "(J)Ljava/lang/Long;"}; break;
            case Type.FLOAT: b = new String[]{"java/lang/Float", "(F)Ljava/lang/Float;"}; break;
            case Type.DOUBLE: b = new String[]{"java/lang/Double", "(D)Ljava/lang/Double;"}; break;
            default: return;
        }
        mv.visitMethodInsn(Opcodes.INVOKESTATIC, b[0], "valueOf", b[1], false);
    }
    /**
     * Factory configurations from XML (vdo.rio.tools.cm, e.g. the integration bundle's loader
     * importing /tffs0/data/mmdb/*.xml at every start): the importer looks for an existing one
     * by factory pid and the XML's pid as service.pid, but a factory configuration's service.pid
     * is always the generated one (CM_GENERATED_PID_n), so every start made new ones -- and
     * one without a pid matched them all and rewrote every copy. The configuration admin's
     * database grew at each start (TELEPHONY_PARROT_csatmodem.xml: SerialMAC.PID). Here the
     * XML pid ("-" when it has none) goes into the configuration as vdo.xml.pid and the
     * importer looks for that.
     */
    static final String XML_CONFIGURATION = "vdo/rio/tools/cm/XMLConfiguration", XML_PID = "vdo.xml.pid";

    static void xmlConfigurationBody(MethodVisitor mv, String method) {
        String c = XML_CONFIGURATION, str = "Ljava/lang/String;";
        jdk.internal.org.objectweb.asm.Label plain = new jdk.internal.org.objectweb.asm.Label(),
                                            done = new jdk.internal.org.objectweb.asm.Label();
        mv.visitCode();
        mv.visitVarInsn(Opcodes.ALOAD, 0);
        mv.visitFieldInsn(Opcodes.GETFIELD, c, "factoryPid", str);
        mv.visitJumpInsn(Opcodes.IFNULL, plain);
        if (method.equals("getPid")) {          // factoryPid != null: pid, or "-"
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, c, "pid", str);
            mv.visitInsn(Opcodes.DUP);
            mv.visitJumpInsn(Opcodes.IFNONNULL, done);
            mv.visitInsn(Opcodes.POP);
            mv.visitLdcInsn("-");
            mv.visitLabel(done);
            mv.visitInsn(Opcodes.ARETURN);
            mv.visitLabel(plain);
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, c, "pid", str);
            mv.visitInsn(Opcodes.ARETURN);
        } else {                                // factoryPid != null: properties + vdo.xml.pid
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, c, "properties", "Ljava/util/Dictionary;");
            mv.visitJumpInsn(Opcodes.IFNONNULL, done);
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitTypeInsn(Opcodes.NEW, "java/util/Hashtable");
            mv.visitInsn(Opcodes.DUP);
            mv.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/util/Hashtable", "<init>", "()V", false);
            mv.visitFieldInsn(Opcodes.PUTFIELD, c, "properties", "Ljava/util/Dictionary;");
            mv.visitLabel(done);
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, c, "properties", "Ljava/util/Dictionary;");
            mv.visitLdcInsn(XML_PID);
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, c, "getPid", "()" + str, false);
            mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/util/Dictionary", "put",
                               "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", false);
            mv.visitInsn(Opcodes.POP);
            mv.visitLabel(plain);
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, c, "properties", "Ljava/util/Dictionary;");
            mv.visitInsn(Opcodes.ARETURN);
        }
        mv.visitMaxs(4, 1);
        mv.visitEnd();
    }

    /** Whether classes of this loader see vdo.awt.GraphicString (the unit's fonts): looked up
     *  as a resource, not loaded -- a class loaded during a transform is not transformed, so
     *  it would be the original, without unitFont(). */
    static final Map<ClassLoader, Boolean> UNIT_FONTS = java.util.Collections.synchronizedMap(new WeakHashMap<>());
    static boolean seesUnitFonts(ClassLoader loader) {
        if (loader == null) return false;
        return UNIT_FONTS.computeIfAbsent(loader, l -> {
            try { return l.getResource("vdo/awt/GraphicString.class") != null; }
            catch (Throwable t) { return false; }
        });
    }

    static synchronized void note(String key, String rule) {
        if (log == null) {
            try { log = new PrintStream(new FileOutputStream(System.getProperty("fwstub.logfile", "fwstub.log"), true), true); }
            catch (IOException e) { log = System.err; }
        }
        log.println("native stub: " + key + " -> " + rule);
    }

    /** Body of a stubbed native, self-contained (only java.lang): block
     *  (sleep for ever, through interrupts) or return the type's neutral value. */
    static void emitStub(MethodVisitor mv, boolean isStatic, String desc, String rule, String key,
                         String owner, List<String> counters) {
        note(key, rule);
        mv.visitCode();
        if (rule.equals("host")) {          // the host bridge implements it (Host.apply)
            mv.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/System", "getProperties", "()Ljava/util/Properties;", false);
            mv.visitLdcInsn("fwhost.bridge");
            mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/util/Properties", "get", "(Ljava/lang/Object;)Ljava/lang/Object;", false);
            mv.visitTypeInsn(Opcodes.CHECKCAST, "java/util/function/Function");
            Type[] args = Type.getArgumentTypes(desc);
            mv.visitLdcInsn(args.length + 2);
            mv.visitTypeInsn(Opcodes.ANEWARRAY, "java/lang/Object");
            mv.visitInsn(Opcodes.DUP); mv.visitInsn(Opcodes.ICONST_0); mv.visitLdcInsn(key); mv.visitInsn(Opcodes.AASTORE);
            mv.visitInsn(Opcodes.DUP); mv.visitInsn(Opcodes.ICONST_1);
            if (isStatic) mv.visitInsn(Opcodes.ACONST_NULL); else mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitInsn(Opcodes.AASTORE);
            int slot = isStatic ? 0 : 1;
            for (int k = 0; k < args.length; k++) {
                mv.visitInsn(Opcodes.DUP); mv.visitLdcInsn(k + 2);
                Type t = args[k];
                mv.visitVarInsn(t.getOpcode(Opcodes.ILOAD), slot);
                box(mv, t);
                mv.visitInsn(Opcodes.AASTORE);
                slot += t.getSize();
            }
            mv.visitMethodInsn(Opcodes.INVOKEINTERFACE, "java/util/function/Function", "apply", "(Ljava/lang/Object;)Ljava/lang/Object;", true);
            Type ret = Type.getReturnType(desc);
            switch (ret.getSort()) {
                case Type.VOID: mv.visitInsn(Opcodes.POP); mv.visitInsn(Opcodes.RETURN); break;
                case Type.BOOLEAN:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Boolean");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Boolean", "booleanValue", "()Z", false);
                    mv.visitInsn(Opcodes.IRETURN); break;
                case Type.CHAR:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Character");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Character", "charValue", "()C", false);
                    mv.visitInsn(Opcodes.IRETURN); break;
                case Type.BYTE: case Type.SHORT: case Type.INT:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Number");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Number", "intValue", "()I", false);
                    mv.visitInsn(Opcodes.IRETURN); break;
                case Type.LONG:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Number");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Number", "longValue", "()J", false);
                    mv.visitInsn(Opcodes.LRETURN); break;
                case Type.FLOAT:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Number");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Number", "floatValue", "()F", false);
                    mv.visitInsn(Opcodes.FRETURN); break;
                case Type.DOUBLE:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, "java/lang/Number");
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/Number", "doubleValue", "()D", false);
                    mv.visitInsn(Opcodes.DRETURN); break;
                default:
                    mv.visitTypeInsn(Opcodes.CHECKCAST, ret.getSort() == Type.ARRAY ? ret.getDescriptor() : ret.getInternalName());
                    mv.visitInsn(Opcodes.ARETURN);
            }
            mv.visitMaxs(8, slot + 1);
            mv.visitEnd();
            return;
        }
        if (rule.startsWith("seq:")) {      // "seq:2,5": return 2, then 5, then block (int / boolean natives)
            String f = "$fwstub$calls" + counters.size();
            counters.add(f);
            String[] vals = rule.substring(4).split(",");
            mv.visitFieldInsn(Opcodes.GETSTATIC, owner, f, "I");
            mv.visitInsn(Opcodes.DUP);
            mv.visitInsn(Opcodes.ICONST_1);
            mv.visitInsn(Opcodes.IADD);
            mv.visitFieldInsn(Opcodes.PUTSTATIC, owner, f, "I");      // stack: calls before this one
            for (int k = 0; k < vals.length; k++) {
                Label next = new Label();
                mv.visitInsn(Opcodes.DUP);
                mv.visitLdcInsn(k);
                mv.visitJumpInsn(Opcodes.IF_ICMPNE, next);
                mv.visitInsn(Opcodes.POP);
                mv.visitLdcInsn(Integer.parseInt(vals[k].trim()));
                mv.visitInsn(Opcodes.IRETURN);
                mv.visitLabel(next);
            }
            mv.visitInsn(Opcodes.POP);
            rule = "block";
        }
        if (rule.equals("block")) {
            Label start = new Label(), end = new Label(), handler = new Label(), done = new Label();
            mv.visitTryCatchBlock(start, end, handler, "java/lang/InterruptedException");
            mv.visitLabel(start);
            mv.visitLdcInsn(Long.MAX_VALUE);
            mv.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/Thread", "sleep", "(J)V", false);
            mv.visitLabel(end);
            mv.visitJumpInsn(Opcodes.GOTO, start);
            mv.visitLabel(handler);
            mv.visitInsn(Opcodes.POP);
            mv.visitJumpInsn(Opcodes.GOTO, start);
            mv.visitLabel(done);
        }
        Type ret = Type.getReturnType(desc);
        switch (ret.getSort()) {
            case Type.VOID: mv.visitInsn(Opcodes.RETURN); break;
            case Type.BOOLEAN: case Type.BYTE: case Type.CHAR: case Type.SHORT: case Type.INT:
                mv.visitInsn(rule.equals("true") ? Opcodes.ICONST_1 : Opcodes.ICONST_0); mv.visitInsn(Opcodes.IRETURN); break;
            case Type.LONG: mv.visitInsn(Opcodes.LCONST_0); mv.visitInsn(Opcodes.LRETURN); break;
            case Type.FLOAT: mv.visitInsn(Opcodes.FCONST_0); mv.visitInsn(Opcodes.FRETURN); break;
            case Type.DOUBLE: mv.visitInsn(Opcodes.DCONST_0); mv.visitInsn(Opcodes.DRETURN); break;
            default: mv.visitInsn(Opcodes.ACONST_NULL); mv.visitInsn(Opcodes.ARETURN);
        }
        int locals = (Type.getArgumentsAndReturnSizes(desc) >> 2) - (isStatic ? 1 : 0);
        mv.visitMaxs(4, Math.max(locals, 1) + 1);
        mv.visitEnd();
    }
}
