// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.awt.*;
import java.awt.event.MouseAdapter;
import java.awt.event.MouseEvent;
import java.awt.image.BufferedImage;
import java.io.DataInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.*;
import java.util.List;

/**
 * The instrument cluster's display, drawn from the DDP streams the unit sends it (Cluster),
 * shown above the unit in the main window.
 *
 * DDP commands (numbers little-endian): 0x60 SetBackground [style, x, y, width, height] (the
 * area to black); 0x61 PrintTextString [font id (| 8 right, | 16 centred: the unit always
 * sends left), style, x, y, the text's bytes] -- style 0 opaque, 1 inactive, 2 highlighted
 * (inverse), 3 choice, 4 headline, 5 transparent; 0x69 DrawBitmap (a bitmap the cluster holds).
 *
 * The cluster draws text in its own fonts. Their metrics are the unit's (icdFontResources/*.fdx:
 * id, height, baseline, each glyph's offset), so the text is laid out as on the cluster, drawn
 * with a PC font. The turn arrows are pieces of the cluster's symbol font (font 5, OFE) the unit
 * puts together from its symbol table (ICDGuidanceSymbols_VWICD_2D.idx); the host finds which
 * symbol a set of pieces is and draws the unit's own picture of that manoeuvre (the head unit's
 * pictogram of the same name, ResourceRepository.paintGuidance), in the cluster's colour.
 */
final class ClusterView {
    private ClusterView() {}

    // ---- the fonts

    static final class Font5 { byte id; int height, base; short[] offs; String name; }
    static final Map<Integer, Font5> FONTS = new HashMap<>();
    /** The symbol font's id: 5 on highline displays, 4 on premium ones. */
    static volatile int ofe = 5;

    static synchronized void loadFonts() {
        if (!FONTS.isEmpty()) return;
        File[] fs = new File("icdFontResources").listFiles((d, n) -> n.endsWith(".fdx"));
        if (fs == null) return;
        boolean premium = "premium".equals(Cluster.kind());
        for (File f : fs) {
            if (premium != f.getName().startsWith("Premium_") || f.getName().contains("_kyr") || f.getName().contains("To_Highline")) continue;
            try (DataInputStream in = new DataInputStream(new FileInputStream(f))) {
                Font5 font = new Font5();
                font.id = in.readByte();
                font.height = in.readInt();
                font.base = in.readInt();
                in.readInt();
                byte[] name = new byte[Math.max(0, in.readInt())];
                in.readFully(name);
                font.name = new String(name, "ISO-8859-1");
                int n = in.readInt();
                font.offs = new short[Math.max(0, n)];
                for (int i = 0; i < n; i++) font.offs[i] = in.readShort();
                // the symbol font and the premium special characters have no height (their glyphs differ)
                if (font.height <= 0) font.height = font.name.contains("OFE") ? 13 : 24;
                if (font.offs.length >= 257) FONTS.putIfAbsent(font.id & 0xFF, font);
                if (font.name.contains("OFE")) ofe = font.id & 0xFF;
            } catch (Exception e) {
                Agent.note("host: cluster", "font " + f.getName() + ": " + e);
            }
        }
    }

    static int width(Font5 f, int c) { return f.offs[c + 1] - f.offs[c]; }

    // ---- the text's characters (the unit's encoder, backwards)

    static char[] chars;

    static synchronized char[] chars() {
        if (chars != null) return chars;
        char[] t = new char[256];
        for (int i = 0; i < 256; i++) t[i] = (char) i;
        try {
            String enc = "premium".equals(Cluster.kind()) ? "TouaregPremiumEncoder" : "Pq3546Encoder";
            Class<?> c = Class.forName("vdo.rns.app.icdmgr.std.icdset.encoder." + enc, true, Host.firmware);
            Object e = c.getConstructor().newInstance();
            Method m = c.getMethod("getBytes", String.class);
            boolean[] seen = new boolean[256];
            for (int ch = 0x20; ch < 0x3000; ch++) {
                byte[] b = (byte[]) m.invoke(e, String.valueOf((char) ch));
                if (b == null || b.length != 1) continue;
                int v = b[0] & 0xFF;
                // the first character for the byte, but a printable one over a control code (0x85: the ellipsis)
                if (!seen[v] || Character.isISOControl(t[v]) && !Character.isISOControl((char) ch)) { t[v] = (char) ch; seen[v] = true; }
            }
        } catch (Throwable x) {
            Agent.note("host: cluster", "no encoder: " + x);
        }
        // bytes the unit writes itself, no character encodes to (0x85: the ellipsis of a cut name):
        // the cluster's characters there are Windows-1252's
        java.nio.charset.Charset cp = java.nio.charset.Charset.forName("windows-1252");
        for (int v = 0x80; v < 0xA0; v++)
            if (Character.isISOControl(t[v])) {
                char w = new String(new byte[]{(byte) v}, cp).charAt(0);
                if (w != '\uFFFD') t[v] = w;
            }
        return chars = t;
    }

    // ---- the arrows: the unit's symbol table

    static final class Part { byte[] s; int x, y, w, h, mode; }
    static final class Symbol { String name; List<Part> parts = new ArrayList<>(); }
    static List<Symbol> symbols;

    static synchronized List<Symbol> symbols() {
        if (symbols != null) return symbols;
        symbols = new ArrayList<>();
        // the premium display's symbols are the 2.5D ones (bigger pieces), the others' 2D
        File f = new File("resources/VWModelTarget/Guidance/ICDGuidanceSymbols_VWICD_"
                          + ("premium".equals(Cluster.kind()) ? "25D" : "2D") + ".idx");
        try (DataInputStream in = new DataInputStream(new FileInputStream(f))) {
            int n = in.readInt();
            for (int i = 0; i < n; i++) {
                byte[] rec = new byte[in.readInt()];
                in.readFully(rec);
                DataInputStream r = new DataInputStream(new java.io.ByteArrayInputStream(rec));
                Symbol sym = new Symbol();
                sym.name = str(r);
                r.readInt();
                r.readBoolean();
                r.readBoolean();
                int shapes = r.readInt();
                for (int k = 0; k < shapes; k++) {
                    byte[] sh = new byte[r.readInt()];
                    r.readFully(sh);
                    if (k > 0) continue;                  // the symbol itself; then side roads, bars
                    DataInputStream q = new DataInputStream(new java.io.ByteArrayInputStream(sh));
                    str(q);
                    q.readInt();
                    q.readInt();
                    int parts = q.readInt();
                    for (int p = 0; p < parts; p++) {
                        byte[] pb = new byte[q.readInt()];
                        q.readFully(pb);
                        DataInputStream pr = new DataInputStream(new java.io.ByteArrayInputStream(pb));
                        Part part = new Part();
                        part.s = new byte[pr.readInt()];
                        pr.readFully(part.s);
                        part.x = pr.readInt(); part.y = pr.readInt(); part.w = pr.readInt(); part.h = pr.readInt();
                        part.mode = pr.readByte();
                        sym.parts.add(part);
                    }
                }
                if (!sym.parts.isEmpty()) symbols.add(sym);
            }
        } catch (Exception e) {
            Agent.note("host: cluster", "no symbol table: " + e);
        }
        return symbols;
    }

    static String str(DataInputStream in) throws java.io.IOException {
        byte[] b = new byte[Math.max(0, in.readInt())];
        in.readFully(b);
        return new String(b, "ISO-8859-1");
    }

    // ---- the display

    static final class Run { byte[] s; int x, y, style; }
    static final class Page {
        BufferedImage img;
        final List<Run> ofe = new ArrayList<>();   // the symbol font's pieces on the display
    }
    static final Map<Integer, Page> PAGES = new HashMap<>();
    static volatile Canvas canvas;

    static Color fg() { return "premium".equals(Cluster.kind()) ? Color.WHITE : new Color(0xF0, 0xF0, 0xF0); }

    static synchronized Page page(int inst) {
        int[] s = Cluster.size();
        Page p = PAGES.get(inst);
        if (p == null || p.img.getWidth() != s[0] || p.img.getHeight() != s[1]) {
            p = new Page();
            p.img = new BufferedImage(Math.max(1, s[0]), Math.max(1, s[1]), BufferedImage.TYPE_INT_RGB);
            PAGES.put(inst, p);
        }
        return p;
    }

    /** One DDP stream for a page. */
    static void apply(int inst, byte[] d) {
        loadFonts();
        Page p = page(inst);
        synchronized (p) {
            Graphics2D g = p.img.createGraphics();
            int i = 0;
            while (d != null && i + 2 <= d.length) {
                int cmd = d[i] & 0xFF, len = d[i + 1] & 0xFF, at = i + 2;
                if (at + len > d.length) break;
                if (cmd == 0x60 && len >= 9) {
                    int x = le(d, at + 1), y = le(d, at + 3), w = le(d, at + 5), h = le(d, at + 7);
                    g.setColor(Color.BLACK);
                    g.fillRect(x, y, w, h);
                    p.ofe.removeIf(r -> r.x >= x && r.y >= y && r.x < x + w && r.y < y + h);
                } else if (cmd == 0x61 && len >= 6) {
                    int font = d[at] & 7, style = d[at + 1], x = le(d, at + 2), y = le(d, at + 4);   // + 8, 16: alignment
                    byte[] text = Arrays.copyOfRange(d, at + 6, at + len);
                    if (font == ofe) {
                        Run r = new Run();
                        r.s = text; r.x = x; r.y = y; r.style = style;
                        p.ofe.removeIf(o -> o.x == x && o.y == y);
                        p.ofe.add(r);
                    } else {
                        text(g, FONTS.get(d[at] & 0xFF), text, x, y, style);
                    }
                } else if (cmd == 0x69) {
                    Agent.note("host: cluster", "bitmap " + hex(d, at, len));
                }
                i = at + len;
            }
            symbol(g, p);
            g.dispose();
        }
        Canvas c = canvas;
        if (c != null && inst == Cluster.shown) c.repaint();
    }

    static int le(byte[] d, int i) { return (d[i] & 0xFF) | (d[i + 1] & 0xFF) << 8; }

    static String hex(byte[] d, int at, int len) {
        StringBuilder h = new StringBuilder();
        for (int k = at; k < at + len && k < d.length; k++) h.append(String.format("%02x", d[k]));
        return h.toString();
    }

    /** Text in a cluster font: each glyph in its cell, as wide as the unit's metrics say. The
     *  special-characters font (2) holds symbols: 0x03 is the compass's. */
    static void text(Graphics2D g, Font5 f, byte[] s, int x, int y, int style) {
        if (f == null) return;
        if (f.name.startsWith("Premium_Font_3")) { premiumSpecial(g, f, s, x, y, style); return; }
        if (f.name.contains("Sonderzeichen") && !f.name.contains("ODOMI")) {
            int cx = x;
            g.setColor(colour(f));
            for (byte b : s) {
                int c = b & 0xFF, cw = width(f, c), d = Math.min(cw, f.height) - 2;
                if (c == 0x03 && d > 4) {                          // the compass
                    int ox = cx + (cw - d) / 2, oy = y + (f.height - d) / 2;
                    g.drawOval(ox, oy, d, d);
                    g.fillPolygon(new int[]{ox + d / 2 - 2, ox + d / 2, ox + d / 2 + 2}, new int[]{oy + d / 2, oy + 1, oy + d / 2}, 3);
                } else if (c >= 0x20 && c < 0x7F) {
                    text(g, plain(f), new byte[]{b}, cx, y, style);
                }
                cx += cw;
            }
            return;
        }
        char[] t = chars();
        int w = 0;
        for (byte b : s) w += width(f, b & 0xFF);
        boolean inverse = style == 2;
        Color ink = colour(f);
        if (style == 0 || inverse) {
            g.setColor(inverse ? ink : Color.BLACK);
            g.fillRect(x, y, w, f.height);
        }
        int base = f.base > 0 ? f.base : f.height - 2;
        int px = Math.max(6, Math.round(base * 1.2f));
        Font font = new Font(Font.SANS_SERIF, f.name.contains("fett") ? Font.BOLD : Font.PLAIN, px);
        g.setFont(font);
        g.setRenderingHint(RenderingHints.KEY_TEXT_ANTIALIASING, RenderingHints.VALUE_TEXT_ANTIALIAS_OFF);
        FontMetrics m = g.getFontMetrics();
        g.setColor(inverse ? Color.BLACK : ink);
        int cx = x;
        for (byte b : s) {
            int cw = width(f, b & 0xFF);
            String ch = String.valueOf(t[b & 0xFF]);
            int gw = m.stringWidth(ch);
            if (gw > cw && cw > 0) {                     // narrower cell than the PC glyph: squeeze it
                Graphics2D g2 = (Graphics2D) g.create();
                g2.translate(cx, 0);
                g2.scale((double) cw / gw, 1);
                g2.drawString(ch, 0, y + base);
                g2.dispose();
            } else {
                g.drawString(ch, cx + (cw - gw) / 2, y + base);
            }
            cx += cw;
        }
    }

    /** The premium special characters: numbers (digits one lower: 47 is '0'), units, am / pm, and
     *  the flag (46) and clock (45) by the distance and the time to go. */
    static final Map<Integer, String> PREMIUM_SPECIAL = new HashMap<>();
    static {
        for (int i = 0; i <= 9; i++) PREMIUM_SPECIAL.put(47 + i, String.valueOf(i));
        PREMIUM_SPECIAL.put(57, "-"); PREMIUM_SPECIAL.put(58, "."); PREMIUM_SPECIAL.put(59, ":");
        String[] small = {"km", "m", "mls", "mi", "yds", "yd", "ft"};
        for (int i = 0; i < small.length; i++) PREMIUM_SPECIAL.put(60 + i, small[i]);
        String[] big = {"km", "mls", "ml", "mi"};
        for (int i = 0; i < big.length; i++) PREMIUM_SPECIAL.put(74 + i, big[i]);
        PREMIUM_SPECIAL.put(0xBF, "m"); PREMIUM_SPECIAL.put(0xBD, "am"); PREMIUM_SPECIAL.put(0xBE, "pm");
        PREMIUM_SPECIAL.put(32, " ");
    }

    static void premiumSpecial(Graphics2D g, Font5 f, byte[] s, int x, int y, int style) {
        int cx = x, h = f.height;
        Color ink = new Color(0xFF, 0xC8, 0x30);
        for (byte b : s) {
            int c = b & 0xFF, cw = width(f, c);
            String t = PREMIUM_SPECIAL.get(c);
            g.setColor(ink);
            if (c == 46) {                                            // the destination flag
                g.fillRect(cx + 3, y + 3, 2, h - 6);
                g.fillRect(cx + 5, y + 3, Math.max(4, cw - 9), (h - 6) / 2);
            } else if (c == 45) {                                     // the clock
                int d = Math.min(cw, h) - 6;
                int ox = cx + (cw - d) / 2, oy = y + (h - d) / 2;
                g.setStroke(new BasicStroke(2));
                g.drawOval(ox, oy, d, d);
                g.drawLine(ox + d / 2, oy + d / 2, ox + d / 2, oy + 3);
                g.drawLine(ox + d / 2, oy + d / 2, ox + d - 3, oy + d / 2);
                g.setStroke(new BasicStroke(1));
            } else if (t != null && cw > 0) {
                boolean unit = t.length() > 1 || c >= 60;
                Font font = new Font(Font.SANS_SERIF, Font.PLAIN, unit ? Math.max(8, h / 2) : Math.round(h * 0.85f));
                g.setFont(font);
                FontMetrics m = g.getFontMetrics();
                int gw = m.stringWidth(t);
                Graphics2D g2 = (Graphics2D) g.create();
                g2.translate(cx, 0);
                if (gw > cw) g2.scale((double) cw / gw, 1);
                g2.drawString(t, gw > cw ? 0 : (cw - gw) / 2, y + h - (unit ? h / 4 : h / 6));
                g2.dispose();
            }
            cx += cw;
        }
    }

    /** The plain font the special characters' letters are drawn like (font 0). */
    static Font5 plain(Font5 f) {
        Font5 p = new Font5();
        p.id = f.id; p.height = f.height; p.base = f.base > 0 ? f.base : f.height - 3; p.offs = f.offs; p.name = "plain";
        return p;
    }

    static Color colour(Font5 f) {
        if (f.name.contains("gelb")) return new Color(0xFF, 0xC8, 0x30);
        return fg();
    }

    /** The symbol the arrow's pieces make, drawn with the unit's picture of it. */
    static void symbol(Graphics2D g, Page p) {
        if (p.ofe.isEmpty()) return;
        Symbol best = null;
        int bx = 0, by = 0;
        for (Symbol s : symbols()) {
            Part p0 = s.parts.get(0);
            for (Run r : p.ofe) {
                if (!Arrays.equals(r.s, p0.s)) continue;
                int ox = r.x - p0.x, oy = r.y - p0.y;
                boolean all = true;
                for (Part q : s.parts) {
                    boolean found = false;
                    for (Run o : p.ofe) if (o.x == q.x + ox && o.y == q.y + oy && Arrays.equals(o.s, q.s)) { found = true; break; }
                    if (!found) { all = false; break; }
                }
                if (all && (best == null || s.parts.size() > best.parts.size())) { best = s; bx = ox; by = oy; }
            }
        }
        if (best == null) {
            for (Run r : p.ofe) pieces(g, r);         // unknown: the pieces as blocks
            return;
        }
        int x0 = Integer.MAX_VALUE, y0 = Integer.MAX_VALUE, x1 = 0, y1 = 0;
        for (Part q : best.parts) {
            x0 = Math.min(x0, q.x + bx); y0 = Math.min(y0, q.y + by);
            x1 = Math.max(x1, q.x + bx + q.w); y1 = Math.max(y1, q.y + by + q.h);
        }
        Set<Run> used = new HashSet<>();
        for (Part q : best.parts)
            for (Run o : p.ofe) if (o.x == q.x + bx && o.y == q.y + by && Arrays.equals(o.s, q.s)) used.add(o);
        g.setColor(Color.BLACK);
        g.fillRect(x0, y0, x1 - x0, y1 - y0);
        BufferedImage pic = pictogram(best.name);
        if (pic != null) {
            double k = Math.min((double) (x1 - x0) / pic.getWidth(), (double) (y1 - y0) / pic.getHeight());
            int w = Math.max(1, (int) Math.round(pic.getWidth() * k)), h = Math.max(1, (int) Math.round(pic.getHeight() * k));
            g.setRenderingHint(RenderingHints.KEY_INTERPOLATION, RenderingHints.VALUE_INTERPOLATION_BILINEAR);
            g.drawImage(pic, x0 + (x1 - x0 - w) / 2, y0 + (y1 - y0 - h) / 2, w, h, null);
        } else {
            for (Run r : used) pieces(g, r);
        }
        for (Run r : p.ofe) if (!used.contains(r)) pieces(g, r);
    }

    /** Pieces of the symbol font outside a known symbol: the destination flag (0x10) and the clock
     *  (0x0f) by the distance and the time; others (the distance bar, side roads) as their cells. */
    static void pieces(Graphics2D g, Run r) {
        Font5 f = FONTS.get(ofe);
        if (f == null) return;
        int x = r.x, h = f.height;
        g.setColor(fg());
        for (byte b : r.s) {
            int c = b & 0xFF, w = width(f, c);
            if (c == 0x10) {                                  // the destination flag
                g.drawLine(x + 2, r.y + 1, x + 2, r.y + h - 1);
                g.fillRect(x + 3, r.y + 1, w - 5, (h - 2) / 2);
            } else if (c == 0x0F) {                           // the clock
                int d = Math.min(w, h) - 2;
                g.drawOval(x + 1, r.y + 1, d - 1, d - 1);
                g.drawLine(x + d / 2, r.y + 1 + d / 2, x + d / 2, r.y + 3);
                g.drawLine(x + d / 2, r.y + 1 + d / 2, x + d - 3, r.y + 1 + d / 2);
            } else if (w > 2) {
                if (r.style == 2) g.fillRect(x + 1, r.y + 1, w - 2, h - 2);
                else g.drawRect(x + 1, r.y + 1, w - 3, h - 3);
            }
            x += w;
        }
    }

    // ---- the unit's pictograms

    static final Map<String, BufferedImage> PICTURES = new HashMap<>();
    static Map<String, int[]> descriptions;

    /** The head unit's pictogram of a manoeuvre (black and transparent -> the cluster's colour). */
    static synchronized BufferedImage pictogram(String name) {
        if (PICTURES.containsKey(name)) return PICTURES.get(name);
        BufferedImage out = null;
        try {
            int[] info = descriptions().get(name);
            if (info != null) {
                BufferedImage img = new BufferedImage(480, 480, BufferedImage.TYPE_INT_ARGB);
                Graphics2D g = img.createGraphics();
                g.translate(120, 120);                   // the pictures' parts reach beyond their box
                Class<?> repo = Class.forName("vdo.uis.rsm.ResourceRepository", true, Host.firmware);
                Object r = repo.getMethod("getInstance").invoke(null);
                repo.getMethod("paintGuidance", Graphics.class, int[].class).invoke(r, g, info);
                g.dispose();
                if (Cluster.TRACE) javax.imageio.ImageIO.write(img, "png", new File(System.getProperty("java.io.tmpdir"), "pictogram_" + name + ".png"));
                out = ink(img);
            }
        } catch (Throwable t) {
            Agent.note("host: cluster", "pictogram " + name + ": " + t);
        }
        PICTURES.put(name, out);
        return out;
    }

    /** The picture cropped to its drawn pixels: as it is on a colour display, else in the cluster's colour. */
    static BufferedImage ink(BufferedImage img) {
        int x0 = img.getWidth(), y0 = img.getHeight(), x1 = -1, y1 = -1;
        for (int y = 0; y < img.getHeight(); y++)
            for (int x = 0; x < img.getWidth(); x++)
                if ((img.getRGB(x, y) >>> 24) > 170) { x0 = Math.min(x0, x); y0 = Math.min(y0, y); x1 = Math.max(x1, x); y1 = Math.max(y1, y); }
        if (x1 < 0) return null;
        BufferedImage out = new BufferedImage(x1 - x0 + 1, y1 - y0 + 1, BufferedImage.TYPE_INT_ARGB);
        if ("premium".equals(Cluster.kind()))         // a colour display: the picture as it is
            return img.getSubimage(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
        int c = fg().getRGB() & 0xFFFFFF;
        // a monochrome cluster shows the shape: the picture's solid pixels (its arrow and outline,
        // not the soft shadow) in the cluster's colour
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++)
                if ((img.getRGB(x, y) >>> 24) > 170) out.setRGB(x - x0, y - y0, 0xFF000000 | c);
        return out;
    }

    /** Name -> [pictogram id, its default shapes in paint order], from the head unit's pictogram set. */
    static Map<String, int[]> descriptions() throws Exception {
        if (descriptions != null) return descriptions;
        Map<String, int[]> map = new HashMap<>();
        Class<?> table = Class.forName("vdo.rns.app.nav.toolkit.guidance.util.PictogramDescriptionTable", true, Host.firmware);
        Object set = table.getMethod("getPictogramDescriptionSet", int.class).invoke(null, 0);   // VWHU_2D
        Method loaded = set.getClass().getMethod("isLoaded");
        if (!(Boolean) loaded.invoke(set)) set.getClass().getMethod("loadPictogramGroupDescriptions").invoke(set);
        Field groups = set.getClass().getDeclaredField("m_pictogramGroupDescriptions");
        groups.setAccessible(true);
        Object[] gs = (Object[]) groups.get(set);
        for (Object grp : gs == null ? new Object[0] : gs) {
            if (grp == null) continue;
            Field f = grp.getClass().getDeclaredField("m_pictogramDescriptions");
            f.setAccessible(true);
            Object[] rows = (Object[]) f.get(grp);
            if (rows == null) continue;
            for (Object row : rows) {
                if (row == null) continue;
                for (Object desc : (Object[]) row) {
                    if (desc == null) continue;
                    String id = (String) desc.getClass().getMethod("getPictogramIdentifier").invoke(desc);
                    int pid = (Integer) desc.getClass().getMethod("getPictogramId").invoke(desc);
                    int[][] shapes = (int[][]) desc.getClass().getMethod("getDefaultShapes").invoke(desc);
                    if (id == null || map.containsKey(id) || pid < 0) continue;
                    List<int[]> ss = new ArrayList<>();
                    if (shapes != null) for (int[] s : shapes) if (s != null && s.length > 1 && s[0] >= 0) ss.add(s);
                    ss.sort(Comparator.comparingInt(s -> s[1]));
                    int[] info = new int[ss.size() + 1];
                    info[0] = pid;
                    for (int k = 0; k < ss.size(); k++) info[k + 1] = ss.get(k)[0];
                    map.put(id, info);
                }
            }
        }
        return descriptions = map;
    }

    // ---- the panel above the unit

    static final String[] PAGE_NAMES = {"Navigation", "Audio", "Compass"}, PAGE_KEYS = {"nav", "audio", "compass"};
    static final int[] PAGE_IDS = {Cluster.NAV, Cluster.AUDIO, Cluster.COMPASS};
    /** The Car menu's page choice (kept in step with clicks on the panel). */
    static final List<CheckboxMenuItem> PAGE_ITEMS = new ArrayList<>();

    static void repaint() { Canvas c = canvas; if (c != null) c.repaint(); }

    /** The page kept in the settings (the cluster remembers the driver's page). */
    static int savedPage() {
        String k = HostMenu.SETTINGS.getProperty("clusterpage", "nav");
        for (int i = 0; i < PAGE_KEYS.length; i++) if (PAGE_KEYS[i].equals(k)) return PAGE_IDS[i];
        return Cluster.NAV;
    }

    static int scale() {
        int[] s = Cluster.size();
        return s[0] <= 50 ? 4 : s[0] >= 200 ? 2 : 3;
    }

    /** The cluster's strip for the main window (null without a cluster). */
    static Component panel() {
        if ("none".equals(Cluster.kind())) return null;
        int[] s = Cluster.size();
        int k = scale(), pad = 12;
        Canvas c = new Canvas() {
            @Override public void paint(Graphics g0) {
                Graphics2D g = (Graphics2D) g0;
                g.setColor(new Color(0x1a, 0x1a, 0x1c));
                g.fillRect(0, 0, getWidth(), getHeight());
                int w = s[0] * k, h = s[1] * k, x = (getWidth() - w) / 2, y = pad;
                g.setColor(new Color(0x05, 0x05, 0x06));
                g.fillRoundRect(x - 8, y - 6, w + 16, h + 12, 14, 14);
                Page p = page(Cluster.shown);
                synchronized (p) {
                    g.setRenderingHint(RenderingHints.KEY_INTERPOLATION, RenderingHints.VALUE_INTERPOLATION_NEAREST_NEIGHBOR);
                    g.drawImage(p.img, x, y, w, h, null);
                }
                g.setColor(new Color(0x70, 0x70, 0x74));
                g.setFont(new Font(Font.SANS_SERIF, Font.PLAIN, 11));
                String label = PAGE_NAMES[Cluster.shown == Cluster.NAV ? 0 : Cluster.shown == Cluster.AUDIO ? 1 : 2] + "  (click: next page)";
                g.drawString(label, x + w + 20, y + h - 4);
            }
            @Override public void update(Graphics g) { paint(g); }
            @Override public Dimension getPreferredSize() { return new Dimension(200, s[1] * k + 2 * pad); }
        };
        c.addMouseListener(new MouseAdapter() {
            @Override public void mousePressed(MouseEvent e) {
                int k = Cluster.shown == Cluster.NAV ? 1 : Cluster.shown == Cluster.AUDIO ? 2 : 0;
                Cluster.show(PAGE_IDS[k]);
                HostMenu.SETTINGS.setProperty("clusterpage", PAGE_KEYS[k]);
                HostMenu.save();
                for (int i = 0; i < PAGE_ITEMS.size(); i++) PAGE_ITEMS.get(i).setState(i == k);
                c.repaint();
            }
        });
        canvas = c;
        return c;
    }
}
