// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.awt.Menu;
import java.awt.MenuItem;
import java.util.ArrayList;
import java.util.List;
import javax.swing.DefaultListModel;
import javax.swing.JButton;
import javax.swing.JDialog;
import javax.swing.JLabel;
import javax.swing.JList;
import javax.swing.JPanel;
import javax.swing.JScrollPane;
import javax.swing.SwingUtilities;

/**
 * The window's Phone menu: which phone the car's phone box (fwstub.Phone) uses. In the car the
 * phone is paired with the box once and then connects by itself; here the PC's Bluetooth is the
 * box, so the phone is chosen from the PC's devices (paired ones, or ones in range: Windows then
 * asks to confirm the pairing code), kept in the settings (phoneaddress) and connected at each
 * start.
 */
final class PhoneMenu {
    private PhoneMenu() {}

    static MenuItem status;
    static String state = "No phone connected";
    static JDialog dialog;
    static DefaultListModel<String> model;
    static final List<String> ADDRESSES = new ArrayList<>();
    static JLabel note;
    static JButton search;

    static Menu create() {
        Menu m = new Menu("Phone");
        status = new MenuItem(Phone.coded ? state : "Phone box not coded (Coding: Phone box)");
        status.setEnabled(false);
        m.add(status);
        m.addSeparator();
        MenuItem connect = new MenuItem("Connect a phone...");
        connect.addActionListener(e -> SwingUtilities.invokeLater(PhoneMenu::chooser));
        m.add(connect);
        MenuItem disconnect = new MenuItem("Disconnect the phone");
        disconnect.addActionListener(e -> {
            HostMenu.SETTINGS.remove("phoneaddress");
            HostMenu.save();
            HostMenu.APPLY.execute(() -> Phone.command("disconnect"));
        });
        m.add(disconnect);
        MenuItem book = new MenuItem("Read the phonebook again");
        book.addActionListener(e -> HostMenu.APPLY.execute(() -> Phone.command("phonebook")));
        m.add(book);
        return m;
    }

    /** The phone's state changed (fwstub.Phone). */
    static void phoneChanged() {
        state = Phone.connected ? "Connected: " + Phone.phoneName : "No phone connected";
        if (status != null) status.setLabel(state);
    }

    /** A line of phoneserver the box doesn't use: the device list, the connecting state, errors. */
    static void event(String line) {
        String[] t = line.split("\t", -1);
        String[] w = t[0].split(" ");
        switch (w[0]) {
            case "device":
                if (w.length >= 3) {
                    String name = t.length > 1 && !t[1].isEmpty() ? t[1] : w[1];
                    String label = name + "  (" + w[1] + (w[2].equals("1") ? ", paired" : "") + ")";
                    SwingUtilities.invokeLater(() -> {
                        if (model == null || ADDRESSES.contains(w[1])) return;
                        ADDRESSES.add(w[1]);
                        model.addElement(label);
                    });
                }
                break;
            case "devices":
                SwingUtilities.invokeLater(() -> {
                    if (search != null) search.setEnabled(true);
                    if (note != null && model != null)
                        note.setText(model.isEmpty() ? "No devices. Search for phones in range (the phone visible in its Bluetooth settings)."
                                                     : "Choose the phone and connect.");
                });
                break;
            case "phone":
                if (w.length > 1 && w[1].equals("connecting")) {
                    state = "Connecting...";
                    if (status != null) status.setLabel(state);
                }
                break;
            case "error": {
                String msg = line.substring(Math.min(line.length(), 6));
                Agent.note("host: phone", msg);
                SwingUtilities.invokeLater(() -> { if (note != null) note.setText(msg); });
                break;
            }
            default:
                break;
        }
    }

    /** The device chooser. */
    static void chooser() {
        if (!Phone.coded) {
            javax.swing.JOptionPane.showMessageDialog(null, "The unit has no phone box coded: tick Coding > Phone box and restart.",
                                                      "Phone", javax.swing.JOptionPane.INFORMATION_MESSAGE);
            return;
        }
        if (dialog != null) { dialog.toFront(); return; }
        dialog = new JDialog((java.awt.Frame) null, "Connect a phone", false);
        model = new DefaultListModel<>();
        ADDRESSES.clear();
        JList<String> list = new JList<>(model);
        note = new JLabel("Reading the PC's Bluetooth devices...");
        search = new JButton("Search for phones in range");
        JButton connect = new JButton("Connect");
        JButton close = new JButton("Close");
        search.addActionListener(e -> {
            search.setEnabled(false);
            note.setText("Searching (about 8 seconds)...");
            HostMenu.APPLY.execute(() -> Phone.command("devices search"));
        });
        connect.addActionListener(e -> {
            int i = list.getSelectedIndex();
            if (i < 0) return;
            String addr = ADDRESSES.get(i);
            HostMenu.SETTINGS.setProperty("phoneaddress", addr);
            HostMenu.save();
            Agent.note("host: phone", "connect " + addr);
            HostMenu.APPLY.execute(() -> Phone.command("connect " + addr));
            note.setText("Connecting (a phone not yet paired asks to confirm the code, as does Windows)...");
        });
        close.addActionListener(e -> dialog.dispose());
        dialog.addWindowListener(new java.awt.event.WindowAdapter() {
            @Override public void windowClosed(java.awt.event.WindowEvent e) { dialog = null; model = null; note = null; search = null; }
        });
        JPanel buttons = new JPanel();
        buttons.add(search);
        buttons.add(connect);
        buttons.add(close);
        dialog.getContentPane().add(note, java.awt.BorderLayout.NORTH);
        dialog.getContentPane().add(new JScrollPane(list), java.awt.BorderLayout.CENTER);
        dialog.getContentPane().add(buttons, java.awt.BorderLayout.SOUTH);
        dialog.setSize(520, 320);
        dialog.setLocationRelativeTo(null);
        dialog.setDefaultCloseOperation(JDialog.DISPOSE_ON_CLOSE);
        dialog.setVisible(true);
        HostMenu.APPLY.execute(() -> Phone.command("devices"));
    }
}
