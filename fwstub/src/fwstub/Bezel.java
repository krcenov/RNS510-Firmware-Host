// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.awt.*;
import java.awt.event.*;
import java.awt.image.BufferedImage;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * The unit's front: a photo of the RNS-510 bezel (fwstub/bezel_photo.png in the jar) in
 * the screen window's owner frame, with the firmware's 800x480 screen window kept in the
 * photo's glass. The photo's buttons send the unit's hard-key events and its knobs the
 * rotary events (click: press; mouse wheel: turn).
 *
 * All boxes are in the photo's own pixels (1535 x 819). The photo is scaled so its glass
 * is exactly the unit's 800x480 screen: the glass in the photo is wider (965 x 530, 1.82 : 1
 * against the screen's 1.67 : 1), so it is scaled less across than down. The screen stays
 * pixel for pixel, and fills the glass.
 */
final class Bezel {
    private Bezel() {}

    static final int PHOTO_W = 1535, PHOTO_H = 819;
    static final Rectangle GLASS = box(290, 182, 1255, 712);
    static final int SCREEN_W = 800, SCREEN_H = 480;

    /** Buttons: box -> the key name in the firmware's HK_<name>_Pressed events. */
    static final Map<Rectangle, String> KEYS = new LinkedHashMap<>();
    static {
        KEYS.put(box(65, 158, 210, 250), "Radio");
        KEYS.put(box(65, 250, 210, 345), "Media");
        KEYS.put(box(65, 345, 210, 440), "Phone");
        KEYS.put(box(65, 440, 210, 535), "Tone");
        KEYS.put(box(1335, 158, 1458, 250), "Map");
        KEYS.put(box(1335, 250, 1458, 345), "Navi");
        KEYS.put(box(1335, 345, 1458, 440), "Traffic");
        KEYS.put(box(1335, 440, 1458, 535), "Setup");
        KEYS.put(box(90, 58, 193, 110), "Prev");
        KEYS.put(box(200, 58, 302, 110), "Next");
        KEYS.put(box(1237, 57, 1340, 110), "Eject");
    }
    static final Rectangle LEFT_KNOB = box(38, 580, 210, 755);     // volume; press: on / off
    static final Rectangle RIGHT_KNOB = box(1322, 590, 1495, 760);  // the menu / zoom knob
    static final long LONG_MS = 1500, ULTRA_LONG_MS = 5000;        // hold times for Long / UltraLong

    static Rectangle box(int x0, int y0, int x1, int y1) { return new Rectangle(x0, y0, x1 - x0, y1 - y0); }

    static double scaleX = (double) SCREEN_W / GLASS.width, scaleY = (double) SCREEN_H / GLASS.height;
    static volatile Component front;   // the photo, once shown
    static volatile Window screen;     // the firmware's screen window, once the bezel is built

    /** A scripted click on the photo (photo pixels), held `ms`; or `wheel` steps there. */
    static void click(int x, int y, long ms, int wheel) {
        Component c = front;
        if (c == null) { Agent.note("host: bezel", "not shown yet"); return; }
        int vx = (int) Math.round(x * scaleX), vy = (int) Math.round(y * scaleY);
        EventQueue q = Toolkit.getDefaultToolkit().getSystemEventQueue();
        long now = System.currentTimeMillis();
        if (wheel != 0) {
            q.postEvent(new MouseWheelEvent(c, MouseEvent.MOUSE_WHEEL, now, 0, vx, vy, 0, false,
                                            MouseWheelEvent.WHEEL_UNIT_SCROLL, 3, wheel));
            return;
        }
        @SuppressWarnings("deprecation") int down = InputEvent.BUTTON1_MASK;
        q.postEvent(new MouseEvent(c, MouseEvent.MOUSE_PRESSED, now, down, vx, vy, 1, false, MouseEvent.BUTTON1));
        Host.sleep(ms);
        q.postEvent(new MouseEvent(c, MouseEvent.MOUSE_RELEASED, System.currentTimeMillis(), down, vx, vy, 1, false, MouseEvent.BUTTON1));
    }

    /** Waits for the firmware's screen window, then puts it in the bezel (on the AWT thread). */
    static void show() {
        Thread t = new Thread(() -> {
            Window screen = null;
            for (int k = 0; k < 600 && screen == null; k++) {
                for (Window w : Window.getWindows())
                    if (w.isShowing() && w.getWidth() == SCREEN_W && w.getHeight() == SCREEN_H) screen = w;
                if (screen == null) Host.sleep(500);
            }
            if (screen == null) { Agent.note("host: bezel", "no screen window"); return; }
            BufferedImage photo;
            try (java.io.InputStream in = Bezel.class.getResourceAsStream("/fwstub/bezel_photo.png")) {
                photo = in == null ? null : javax.imageio.ImageIO.read(in);
            } catch (Exception e) {
                photo = null;
            }
            if (photo == null) { Agent.note("host: bezel", "no bezel photo in the jar"); return; }
            final Window w = screen;
            final BufferedImage p = photo;
            EventQueue.invokeLater(() -> build(w, p));
        }, "fwstub host: bezel");
        t.setDaemon(true);
        t.start();
    }

    static void build(Window screen, BufferedImage photo) {
        // the screen window's owner frame (the firmware's own, never shown) holds the photo:
        // owned windows stay above their owner and move to the front with it
        Frame frame = screen.getOwner() instanceof Frame ? (Frame) screen.getOwner() : new Frame();
        int w = (int) Math.round(PHOTO_W * scaleX), h = (int) Math.round(PHOTO_H * scaleY);
        Image scaled = photo.getScaledInstance(w, h, Image.SCALE_SMOOTH);
        Canvas front = new Canvas() {
            @Override public void paint(Graphics g) {
                g.drawImage(scaled, 0, 0, this);
                Rectangle s = toView(GLASS);
                g.setColor(Color.BLACK);
                g.fillRect(s.x, s.y, s.width, s.height);
            }
            @Override public void update(Graphics g) { paint(g); }
            @Override public Dimension getPreferredSize() { return new Dimension(w, h); }
        };
        Bezel.front = front;
        Bezel.screen = screen;
        Input input = new Input(front);
        input.screen = screen;
        front.addMouseListener(input);
        front.addMouseMotionListener(input);
        front.addMouseWheelListener(input);
        frame.setTitle("RNS 510");
        frame.setMenuBar(HostMenu.create());     // the coding and the car's settings
        frame.setResizable(false);
        frame.setLayout(new BorderLayout());
        frame.add(front, BorderLayout.CENTER);
        Component cluster = ClusterView.panel();    // the instrument cluster's display, above the unit
        if (cluster != null) frame.add(cluster, BorderLayout.NORTH);
        frame.pack();
        frame.addWindowListener(new WindowAdapter() {
            @Override public void windowClosing(WindowEvent e) { System.exit(0); }
            @Override public void windowActivated(WindowEvent e) { screen.toFront(); }
        });
        Runnable place = () -> {
            if (!front.isShowing()) return;
            Point o = front.getLocationOnScreen();
            Rectangle g = toView(GLASS);
            Point at = new Point(o.x + g.x + (g.width - SCREEN_W) / 2, o.y + g.y + (g.height - SCREEN_H) / 2);
            if (!screen.getLocation().equals(at)) screen.setLocation(at);
        };
        ComponentAdapter follow = new ComponentAdapter() {
            @Override public void componentMoved(ComponentEvent e) { place.run(); }
            @Override public void componentShown(ComponentEvent e) { place.run(); }
        };
        frame.addComponentListener(follow);
        screen.addComponentListener(follow);   // the firmware may move its window back
        frame.setVisible(true);
        place.run();
        screen.toFront();
        Agent.note("host: bezel", "shown in " + frame.getClass().getName() + (frame == screen.getOwner() ? " (the screen's owner)" : ""));
    }

    static Rectangle toView(Rectangle r) {
        int x0 = (int) Math.round(r.x * scaleX), y0 = (int) Math.round(r.y * scaleY);
        return new Rectangle(x0, y0, (int) Math.round((r.x + r.width) * scaleX) - x0,
                             (int) Math.round((r.y + r.height) * scaleY) - y0);
    }

    /** Clicks, holds and the mouse wheel on the photo. */
    static final class Input extends MouseAdapter {
        final Component front;
        String held;                      // the key held down
        boolean longSent, ultraSent;
        javax.swing.Timer timer;

        Input(Component front) { this.front = front; }

        static Point photo(MouseEvent e) {
            return new Point((int) Math.round(e.getX() / scaleX), (int) Math.round(e.getY() / scaleY));
        }

        static String keyAt(Point p) {
            for (Map.Entry<Rectangle, String> k : KEYS.entrySet())
                if (k.getKey().contains(p)) return k.getValue();
            return null;
        }

        /** The screen window, for clicks in the glass: the map layer and the colour-keyed
         *  screen let them through to here, and they go on to the screen as touches. */
        Window screen;
        boolean touching;

        boolean toScreen(MouseEvent e) {
            if (screen == null || !screen.isShowing()) return false;
            Point s = screen.getLocationOnScreen(), o = front.getLocationOnScreen();
            int x = e.getX() + o.x - s.x, y = e.getY() + o.y - s.y;
            boolean inside = x >= 0 && y >= 0 && x < SCREEN_W && y < SCREEN_H;
            if (!inside && !(touching && e.getID() != MouseEvent.MOUSE_PRESSED)) return false;
            Component at = screen.findComponentAt(Math.max(0, Math.min(SCREEN_W - 1, x)), Math.max(0, Math.min(SCREEN_H - 1, y)));
            Component target = at;
            while (target != null && target.isLightweight()) target = target.getParent();
            if (target == null) target = screen;
            int tx = x, ty = y;
            for (Component c = target; c != null && c != screen; c = c.getParent()) {
                tx -= c.getX();
                ty -= c.getY();
            }
            @SuppressWarnings("deprecation") int down = InputEvent.BUTTON1_MASK;
            Toolkit.getDefaultToolkit().getSystemEventQueue().postEvent(new MouseEvent(target, e.getID(), e.getWhen(),
                    e.getID() == MouseEvent.MOUSE_MOVED ? 0 : down, tx, ty, e.getClickCount(), false, MouseEvent.BUTTON1));
            if (e.getID() == MouseEvent.MOUSE_PRESSED) touching = true;
            if (e.getID() == MouseEvent.MOUSE_RELEASED) touching = false;
            return true;
        }

        @Override public void mouseDragged(MouseEvent e) { if (touching) toScreen(e); }
        @Override public void mouseClicked(MouseEvent e) { if (touching || screen != null) toScreen(e); }

        @Override public void mousePressed(MouseEvent e) {
            if (e.getButton() != MouseEvent.BUTTON1) return;
            if (toScreen(e)) return;
            Point p = photo(e);
            if (LEFT_KNOB.contains(p)) { Host.rotary(false, "Volume_Enter", 1); return; }
            if (RIGHT_KNOB.contains(p)) { Host.rotary(true, "DDS_Enter", 1); return; }
            String k = keyAt(p);
            if (k == null) return;
            held = k;
            longSent = ultraSent = false;
            Host.hardKey("HK_" + k + "_Pressed");
            long t0 = System.currentTimeMillis();
            timer = new javax.swing.Timer(100, a -> {
                long held_ms = System.currentTimeMillis() - t0;
                if (!longSent && held_ms >= LONG_MS) { longSent = true; Host.hardKey("HK_" + k + "_LongPressed"); }
                if (!ultraSent && held_ms >= ULTRA_LONG_MS) { ultraSent = true; Host.hardKey("HK_" + k + "_UltraLongPressed"); }
            });
            timer.start();
        }

        @Override public void mouseReleased(MouseEvent e) {
            if (touching) { toScreen(e); return; }
            if (held == null) return;
            timer.stop();
            Host.hardKey("HK_" + held + (longSent ? "_LongReleased" : "_Released"));
            held = null;
        }

        @Override public void mouseWheelMoved(MouseWheelEvent e) {
            Point p = photo(e);
            int n = e.getWheelRotation();   // < 0: wheel up, turned clockwise
            if (n == 0) return;
            if (LEFT_KNOB.contains(p)) Host.rotary(false, n < 0 ? "Volume_Right" : "Volume_Left", Math.abs(n));
            else if (RIGHT_KNOB.contains(p)) Host.rotary(true, n < 0 ? "DDS_Right" : "DDS_Left", Math.abs(n));
        }

        @Override public void mouseMoved(MouseEvent e) {
            Point p = photo(e);
            boolean hot = keyAt(p) != null || LEFT_KNOB.contains(p) || RIGHT_KNOB.contains(p);
            front.setCursor(Cursor.getPredefinedCursor(hot ? Cursor.HAND_CURSOR : Cursor.DEFAULT_CURSOR));
        }
    }
}
