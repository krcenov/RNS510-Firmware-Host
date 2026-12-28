// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package vdo.awt;

import java.awt.Image;
import java.awt.Rectangle;
import java.awt.image.BufferedImage;
import java.io.*;
import java.net.URL;
import java.util.zip.InflaterInputStream;
import javax.imageio.ImageIO;

/**
 * The image manager the firmware's vdo.awt.ImageManager loads on a system
 * other than VxWorks (not shipped in the firmware): Java 2D instead of
 * WindML. Reads PNG, JPEG, GIF (ImageIO) and the firmware's DDB images
 * ("DDBDDB\x01B__RGB555", u16 width, height, format at offset 16, then
 * zlib: an RGB555 plane and an alpha plane). An existing image passed in
 * is not reused: a new one is returned.
 */
public class JDKImageManager extends ImageManager {
    @Override public int getFreeVideoMemorySize() { return 64 << 20; }
    @Override public int getLargestVideoMemoryBlockSize() { return 32 << 20; }
    @Override public int getGraphicsMemorySize(Image img) {
        return img == null ? 0 : 4 * Math.max(0, img.getWidth(null)) * Math.max(0, img.getHeight(null));
    }

    @Override public Image createImage(int w, int h, int layer, int target) {
        return new BufferedImage(Math.max(1, w), Math.max(1, h), BufferedImage.TYPE_INT_ARGB);
    }

    static Image decode(byte[] b) throws IOException {
        if (b.length > 22 && b[0] == 'D' && b[1] == 'D' && b[2] == 'B') {
            int w = ((b[16] & 255) << 8) | (b[17] & 255), h = ((b[18] & 255) << 8) | (b[19] & 255);
            byte[] raw;
            try (InputStream in = new InflaterInputStream(new ByteArrayInputStream(b, 22, b.length - 22))) {
                raw = in.readAllBytes();
            }
            int n = w * h;
            BufferedImage img = new BufferedImage(w, h, BufferedImage.TYPE_INT_ARGB);
            int[] px = new int[n];
            boolean hasAlpha = raw.length >= 3 * n;
            for (int i = 0; i < n; i++) {
                int c = ((raw[2 * i] & 255) << 8) | (raw[2 * i + 1] & 255);
                int r = ((c >> 10) & 31) * 255 / 31, g = ((c >> 5) & 31) * 255 / 31, bl = (c & 31) * 255 / 31;
                int a = hasAlpha ? raw[2 * n + i] & 255 : 255;
                px[i] = (a << 24) | (r << 16) | (g << 8) | bl;
            }
            img.setRGB(0, 0, w, h, px, 0, w);
            return img;
        }
        BufferedImage img = ImageIO.read(new ByteArrayInputStream(b));
        if (img == null) throw new IOException("unknown image format");
        return img;
    }

    static byte[] read(InputStream in) throws IOException { try (in) { return in.readAllBytes(); } }

    @Override public Image readImage(Image old, URL url, int target) throws IOException { return decode(read(url.openStream())); }
    @Override public Image readImage(Image old, String path, int target) throws IOException { return decode(read(new FileInputStream(path))); }
    @Override public Image readImage(Image old, byte[] data, int target) {
        try { return decode(data); } catch (IOException e) { return null; }
    }
    @Override public Image readImage(Image old, RandomAccessFile f, int length, int target) throws IOException {
        byte[] b = new byte[length]; f.readFully(b); return decode(b);
    }
    @Override public Image readImage(String path, int layer, int target) throws IOException { return decode(read(new FileInputStream(path))); }
    @Override public Image readImage(URL url, int layer, int target) throws IOException { return decode(read(url.openStream())); }
    @Override public Image readImage(byte[] data, int layer, int target) { return readImage(null, data, target); }
    @Override public Image readImage(RandomAccessFile f, int length, int layer, int target) throws IOException {
        byte[] b = new byte[length]; f.readFully(b); return decode(b);
    }

    @Override public boolean writeDdb(Image a, Rectangle r, Image b, String s, int i, int j, int k) { return false; }
    @Override public boolean writeDdb(String a, Rectangle r, Image b, String s, int i, int j, int k, int l) { return false; }
    @Override public boolean writeDdb(byte[] a, Rectangle r, Image b, String s, int i, int j, int k, int l) { return false; }
}
