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
                public MethodVisitor visitMethod(int acc, String mname, String desc, String sig, String[] exc) {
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
                    return new MethodVisitor(Opcodes.ASM9, mv) {
                        boolean screenCalls;   // a getLocationOnScreen() call rewritten (more stack)
                        boolean fontCalls;     // a getFontMetrics() call rewritten
                        @Override
                        public void visitCode() {
                            super.visitCode();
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
                            int more = (rules ? 2 : 0) + (screenCalls ? 5 : 0) + (fontCalls ? 1 : 0);
                            super.visitMaxs(Math.max(trace ? 6 : 0, st + more), loc);
                        }

                        @Override
                        public void visitLdcInsn(Object v) {
                            if ("os.name".equals(v) && !REAL_OS.contains(name)) {   // the firmware sees the unit's OS
                                changed[0] = true;
                                v = "fwstub.os.name";
                            }
                            super.visitLdcInsn(v);
                        }

                        @Override
                        public void visitMethodInsn(int op, String owner, String n, String d, boolean itf) {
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
