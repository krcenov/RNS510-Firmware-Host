// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package vdo.awt;

import java.awt.Font;
import java.awt.Graphics2D;
import java.awt.RenderingHints;
import java.awt.font.FontRenderContext;
import java.util.HashMap;
import java.util.Map;
import java.util.Properties;

/** Java 2D body for the firmware's vdo.awt.GraphicString, whose own body measures and
 *  draws through WindML's native font peer. The agent loads this in its place.
 *  Fonts are the unit's own: the firmware's font.properties names the TrueType file
 *  for each font name and style (e.g. vwthesissanssemibold.plain.0 =
 *  VWThesisSansSemiboldCaps -> /tffs0/lib/sys/fonts/VWThesisSansSemiboldCaps.ttf),
 *  which holds the unit's private symbols too; names it lacks keep Java's font. */
public class GraphicString {
    private static final FontRenderContext FRC = new FontRenderContext(null, true, true);
    private static final String PROPERTIES = "/tffs0/lib/vm/lib/font.properties", DIR = "/tffs0/lib/sys/fonts/";
    private static Properties table;
    private static final Map<String, Font> FILES = new HashMap<>();    // file name -> font (size 1)
    private static final Map<String, Font> SIZED = new HashMap<>();    // name/style/size -> font

    private final String str;
    private final Font font;
    private int width = -1;

    public GraphicString(String s, Font f) {
        if (s == null || f == null) throw new IllegalArgumentException();
        str = s;
        font = unitFont(f);
    }

    /** The unit's font for a firmware font (its TrueType file by font.properties). The agent
     *  also sends the firmware's font metrics through here, so text is measured in the font
     *  it is drawn in. */
    public static synchronized Font unitFont(Font f) {
        if (f == null) return null;
        String key = f.getName().toLowerCase() + "/" + f.getStyle() + "/" + f.getSize2D();
        Font hit = SIZED.get(key);
        if (hit != null) return hit;
        Font out = f;
        try {
            if (table == null) {
                table = new Properties();
                try (java.io.InputStream in = new java.io.FileInputStream(PROPERTIES)) {
                    table.load(in);
                }
            }
            String style = f.isBold() ? (f.isItalic() ? "bolditalic" : "bold") : f.isItalic() ? "italic" : "plain";
            String file = table.getProperty(f.getName().toLowerCase() + "." + style + ".0");
            if (file != null && new java.io.File(DIR + file + ".ttf").isFile()) {
                Font base = FILES.get(file);
                if (base == null) {
                    base = Font.createFont(Font.TRUETYPE_FONT, new java.io.File(DIR + file + ".ttf"));
                    FILES.put(file, base);
                }
                out = base.deriveFont(f.getSize2D());
            }
        } catch (Exception e) {
            System.err.println("GraphicString: font " + f + ": " + e);
        }
        SIZED.put(key, out);
        return out;
    }

    public int getWidth() {
        if (width < 0) width = (int) Math.ceil(font.getStringBounds(str, FRC).getWidth());
        return width;
    }

    public void drawString(Graphics2D g, int x, int y) {
        Font old = g.getFont();
        g.setFont(font);
        g.setRenderingHint(RenderingHints.KEY_TEXT_ANTIALIASING, RenderingHints.VALUE_TEXT_ANTIALIAS_ON);
        g.drawString(str, x, y);
        g.setFont(old);
    }
}
