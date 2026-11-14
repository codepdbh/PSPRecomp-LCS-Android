package com.psprecomp.vcs;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.zip.GZIPInputStream;

import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Decrypts a retail game's EBOOT.BIN ("~PSP" container) into the plain ELF the
 * runtime loads, so the app can be set up from the user's own ISO without
 * dumping the executable through an emulator first.
 *
 * Only the two first-generation schemes UMD games of 2005-2007 use (PRX types
 * 0 and 1 in PPSSPP's Core/ELF/PrxDecrypter.cpp, whose tables and layout this
 * follows) are handled, with the tags those games carry:
 * <ol>
 *   <li>the 0x150-byte header is rearranged, and for type 1 partly decrypted
 *   with KIRK command 7, then checked against the SHA-1 it carries;</li>
 *   <li>the KIRK command 1 header hidden in it is unscrambled with the tag's
 *   key, and its AES key decrypted with the KIRK 1 key;</li>
 *   <li>that key decrypts the body (AES-128-CBC, zero IV), which may be gzip
 *   compressed.</li>
 * </ol>
 * The body's CMAC is not checked: the SHA-1 already proves the tag and key.
 */
final class PspEbootDecrypter {
    private PspEbootDecrypter() {}

    static final class UnsupportedEbootException extends Exception {
        UnsupportedEbootException(String message) { super(message); }
    }

    private static final int HEADER_SIZE = 0x150;
    private static final int KIRK_HEADER_SIZE = 0x90;
    private static final byte[] KIRK1_KEY = PspSaveCrypto.hex("98c940975c1d10e87fe60ea3fd03a8ba");

    // KIRK key slots used by the tags below (the keyvault index is the slot).
    private static final byte[] KIRK_4B = PspSaveCrypto.hex("0cfd679af9b4724fd78dd6e99642288b");
    private static final byte[] KIRK_5D = PspSaveCrypto.hex("115a5d20d53a8dd39cc5af410f0f186f");

    private static final class Tag {
        final int tag;
        final int[] key;   // 0x90 bytes as little-endian words, already through KIRK 7
        final byte[] kirkKey;
        Tag(int tag, int[] key, byte[] kirkKey) { this.tag = tag; this.key = key; this.kirkKey = kirkKey; }
    }

    private static final int[] KEY_EBOOT_1XX = {
        0x18CB69EF, 0x158E8912, 0xDEF90EBB, 0x4CB0FB23, 0x3687EE18, 0x868D4A6E,
        0x19B5C756, 0xEE16551D, 0xE7CB2D6C, 0x9747C660, 0xCE95143F, 0x2956F477,
        0x03824ADE, 0x210C9DF1, 0x5029EB24, 0x81DFE69F, 0x39C89B00, 0xB00C8B91,
        0xEF2DF9C2, 0xE13A93FC, 0x8B94A4A8, 0x491DD09D, 0x686A400D, 0xCED4C7E4,
        0x96C8B7C9, 0x1EAADC28, 0xA4170B84, 0x505D5DDC, 0x5DA6C3CF, 0x0E5DFA2D,
        0x6E7919B5, 0xCE5E29C7, 0xAAACDB94, 0x45F70CDD, 0x62A73725, 0xCCE6563D};
    private static final int[] KEY_EBOOT_2XX = {
        0xDA8E36FA, 0x5DD97447, 0x76C19874, 0x97E57EAF, 0x1CAB09BD, 0x9835BAC6,
        0x03D39281, 0x03B205CF, 0x2882E734, 0xE714F663, 0xB96E2775, 0xBD8AAFC7,
        0x1DD3EC29, 0xECA4A16C, 0x5F69EC87, 0x85981E92, 0x7CFCAE21, 0xBAE9DD16,
        0xE6A97804, 0x2EEE02FC, 0x61DF8A3D, 0xDD310564, 0x9697E149, 0xC2453F3B,
        0xF91D8456, 0x39DA6BC8, 0xB3E5FEF5, 0x89C593A3, 0xFB5C8ABC, 0x6C0B7212,
        0xE10DD3CB, 0x98D0B2A8, 0x5FD61847, 0xF0DC2357, 0x7701166A, 0x0F5C3B68};

    private static final Tag[] TAGS = {
        new Tag(0x08000000, KEY_EBOOT_1XX, KIRK_4B),
        new Tag(0xC0CB167C, KEY_EBOOT_2XX, KIRK_5D),
    };

    static boolean isEncrypted(byte[] file) {
        return file.length >= 4 && file[0] == '~' && file[1] == 'P' && file[2] == 'S' && file[3] == 'P';
    }

    /** The plain ELF inside an encrypted EBOOT.BIN. */
    static byte[] decrypt(byte[] file) throws UnsupportedEbootException {
        if (!isEncrypted(file) || file.length < HEADER_SIZE + 16)
            throw new UnsupportedEbootException("not an encrypted PSP executable");
        final int tagValue = le32(file, 0xD0);
        Tag tag = null;
        for (Tag t : TAGS) if (t.tag == tagValue) tag = t;
        if (tag == null)
            throw new UnsupportedEbootException(String.format("unknown executable key tag %08X", tagValue));
        final byte[] xor = new byte[0x90];
        for (int i = 0; i < tag.key.length; ++i) putLe32(xor, 4 * i, tag.key[i]);

        // Types 0 and 1 differ only in whether part of the header is encrypted;
        // the SHA-1 tells which one this is.
        byte[] layout = null;
        for (int type = 0; type <= 1 && layout == null; ++type) {
            byte[] candidate = rearrangedHeader(file);
            if (type == 1) kirk7InPlace(candidate, 0x10, 0xA0, tag.kirkKey);
            if (Arrays.equals(Arrays.copyOfRange(candidate, 4, 0x18), headerSha1(xor, candidate)))
                layout = candidate;
        }
        if (layout == null) throw new UnsupportedEbootException("executable header check failed");

        // KIRK command 1 header: kirkBlock (0x90 at 0x40 of the layout), first
        // 0x70 bytes unscrambled with the tag's key.
        final byte[] kirk = Arrays.copyOfRange(layout, 0x40, 0x40 + KIRK_HEADER_SIZE);
        for (int i = 0; i < 0x70; ++i) kirk[i] ^= xor[i + 0x14];
        kirk7InPlace(kirk, 0, 0x70, tag.kirkKey);
        for (int i = 0; i < 0x70; ++i) kirk[i] ^= xor[i + 0x20];
        if (le32(kirk, 0x60) != 1) throw new UnsupportedEbootException("unexpected KIRK mode");
        final int dataSize = le32(kirk, 0x70);
        final int dataOffset = le32(kirk, 0x74);
        // In the file the KIRK header sits at 0x40, followed by the 0x80-byte
        // module header and then the body: data_offset counts from its end.
        final long start = 0x40L + KIRK_HEADER_SIZE + dataOffset;
        final long alignedSize = (dataSize + 15L) & ~15L;
        if (dataSize <= 0 || start + alignedSize > file.length)
            throw new UnsupportedEbootException("executable body out of range");

        final byte[] keys = aes(Cipher.DECRYPT_MODE, "AES/CBC/NoPadding", KIRK1_KEY,
            Arrays.copyOfRange(kirk, 0, 16), 0, 16);
        byte[] body = aes(Cipher.DECRYPT_MODE, "AES/CBC/NoPadding", Arrays.copyOf(keys, 16),
            file, (int) start, (int) alignedSize);
        final int plainSize = le32(file, 0xB0);
        if (plainSize > 0 && plainSize < body.length) body = Arrays.copyOf(body, plainSize);
        if (body.length > 2 && (body[0] & 0xFF) == 0x1F && (body[1] & 0xFF) == 0x8B) body = gunzip(body);
        if (body.length < 4 || body[0] != 0x7F || body[1] != 'E' || body[2] != 'L' || body[3] != 'F')
            throw new UnsupportedEbootException("decrypted executable is not an ELF");
        return body;
    }

    // PRXType0/PRXType1: tag, sha1, unused, kirkBlock (0x110..0x150 then 0x80..0xD0), module header.
    private static byte[] rearrangedHeader(byte[] file) {
        byte[] out = new byte[HEADER_SIZE];
        System.arraycopy(file, 0xD0, out, 0x00, 4);
        System.arraycopy(file, 0xD4, out, 0x04, 0x14);
        System.arraycopy(file, 0xE8, out, 0x18, 0x28);
        System.arraycopy(file, 0x110, out, 0x40, 0x40);
        System.arraycopy(file, 0x80, out, 0x80, 0x50);
        System.arraycopy(file, 0x00, out, 0xD0, 0x80);
        return out;
    }

    private static byte[] headerSha1(byte[] xor, byte[] layout) throws UnsupportedEbootException {
        try {
            MessageDigest sha = MessageDigest.getInstance("SHA-1");
            sha.update(xor, 0, 0x14);
            sha.update(layout, 0x18, HEADER_SIZE - 0x18); // unused, kirkBlock, module header
            return sha.digest();
        } catch (GeneralSecurityException e) {
            throw new UnsupportedEbootException("SHA-1 unavailable");
        }
    }

    /** KIRK command 7: AES-128-CBC decryption with a zero IV, in place. */
    private static void kirk7InPlace(byte[] data, int offset, int length, byte[] key)
            throws UnsupportedEbootException {
        byte[] plain = aes(Cipher.DECRYPT_MODE, "AES/CBC/NoPadding", key, data, offset, length);
        System.arraycopy(plain, 0, data, offset, length);
    }

    private static byte[] aes(int op, String transform, byte[] key, byte[] data, int offset, int length)
            throws UnsupportedEbootException {
        try {
            Cipher cipher = Cipher.getInstance(transform);
            cipher.init(op, new SecretKeySpec(key, "AES"), new IvParameterSpec(new byte[16]));
            return cipher.doFinal(data, offset, length);
        } catch (GeneralSecurityException e) {
            throw new UnsupportedEbootException("AES unavailable: " + e.getMessage());
        }
    }

    private static byte[] gunzip(byte[] data) throws UnsupportedEbootException {
        try (GZIPInputStream in = new GZIPInputStream(new java.io.ByteArrayInputStream(data))) {
            ByteArrayOutputStream out = new ByteArrayOutputStream(data.length * 2);
            byte[] buffer = new byte[64 * 1024];
            for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
            return out.toByteArray();
        } catch (IOException e) {
            throw new UnsupportedEbootException("could not decompress the executable");
        }
    }

    private static int le32(byte[] d, int o) {
        return (d[o] & 0xFF) | (d[o + 1] & 0xFF) << 8 | (d[o + 2] & 0xFF) << 16 | (d[o + 3] & 0xFF) << 24;
    }

    private static void putLe32(byte[] out, int offset, int value) {
        out[offset] = (byte) value;
        out[offset + 1] = (byte) (value >>> 8);
        out[offset + 2] = (byte) (value >>> 16);
        out[offset + 3] = (byte) (value >>> 24);
    }
}
