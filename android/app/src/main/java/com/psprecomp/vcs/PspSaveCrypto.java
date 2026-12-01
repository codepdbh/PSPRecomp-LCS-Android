package com.psprecomp.vcs;

import java.security.GeneralSecurityException;
import java.util.Arrays;

import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Decrypts PSP save data (the DATA.BIN a real PSP or PPSSPP writes when the game
 * asks for an encrypted save), so it can be loaded by this app, which keeps its
 * saves unencrypted.
 *
 * This is the firmware's sceChnnlsv scheme as documented by PPSSPP
 * (Core/HLE/sceChnnlsv.cpp), reduced to what it computes:
 * <ul>
 *   <li>the file starts with a 16-byte seed; XORed with the game's key and
 *   decrypted with KIRK key 0x0E (mode 1/3) or 0x12 (mode 5) it gives a nonce;</li>
 *   <li>the data is XORed with a keystream: AES-CBC decryption, under KIRK key
 *   0x53/0x57/0x64, of the counter blocks nonce[0..12] || n for n = 1, 2, ...;</li>
 *   <li>the file hash kept in PARAM.SFO is an AES-CMAC of the encrypted file,
 *   finished with the mode's constants and the game key. It tells a wrong key
 *   or mode apart from a good decryption.</li>
 * </ul>
 * Only the odd modes (1, 3, 5) are possible: the even ones use the console's
 * own fuse key.
 */
final class PspSaveCrypto {
    private PspSaveCrypto() {}

    // KIRK commands 4/7 key slots used by savedata (PPSSPP ext/libkirk keyvault).
    private static final byte[] KIRK_03 = hex("9802c4e6ec9e9e2ffc634ce42fbb4668");
    private static final byte[] KIRK_04 = hex("99244cd258f51bcbb0619ca73830075f");
    private static final byte[] KIRK_0C = hex("8485c848750843bc9b9aeca79c7f6018");
    private static final byte[] KIRK_0E = hex("c871fdb3bcc5d2f2e2d7729ddf826882");
    private static final byte[] KIRK_10 = hex("32295bd5eaf7a34216c88e48ff50d371");
    private static final byte[] KIRK_12 = hex("5dc71139d01938bc027fdddcb0837d9d");
    private static final byte[] KIRK_53 = hex("affe8eb13dd17ed80a61241c959256b6");
    private static final byte[] KIRK_57 = hex("1c9bc490e3066481fa59fdb600bb2870");
    private static final byte[] KIRK_64 = hex("03b302e85ff381b13b8daa2a90ff5e61");

    private static final byte[] HASH_198C = hex("faaa50ec2fde5493ad14b2cea53005df");
    private static final byte[] HASH_19BC = hex("cb15f407f96a523c04b9b2ee5c53fa86");
    private static final byte[] KEY_19CC = hex("7044a3aeef5da5f2857ff2d694f5363b");
    private static final byte[] KEY_19DC = hex("ec6d29592635a57f972a0dbca3263300");
    private static final byte[] KEY_199C = hex("36a53eacc5269ea383d9ec256c484872");
    private static final byte[] KEY_19AC = hex("d8c0b0f33e6b7685fdfb4d7d451e9203");

    /** Thrown when the data does not decrypt: wrong key, mode or a damaged file. */
    static final class BadSaveException extends Exception {
        BadSaveException(String message) { super(message); }
    }

    /**
     * Mode from PARAM.SFO's SAVEDATA_PARAMS first byte: 0 means not encrypted.
     */
    static int modeFromParams(int flag) {
        switch (flag & 0xFF) {
            case 0x00: return 0;
            case 0x21: return 3;
            case 0x41: return 5;
            default: return 1;
        }
    }

    /**
     * Returns the plain data. {@code gameKey} is the 16-byte key the game passes
     * to the savedata utility (ignored in mode 1). When {@code expectedHash} is
     * given (from SAVEDATA_FILE_LIST) the result is verified against it.
     */
    static byte[] decrypt(byte[] file, int mode, byte[] gameKey, byte[] expectedHash)
            throws BadSaveException {
        if (mode != 1 && mode != 3 && mode != 5)
            throw new BadSaveException("unsupported save encryption mode " + mode);
        if (file.length <= 16) throw new BadSaveException("file too short");
        final boolean keyed = mode != 1;
        if (keyed && (gameKey == null || gameKey.length != 16))
            throw new BadSaveException("this save needs the game's key");

        final int aligned = (file.length + 15) & ~15;
        final byte[] buffer = Arrays.copyOf(file, aligned); // zero padded, as the firmware hashes it

        if (expectedHash != null) {
            byte[] hash = fileHash(buffer, mode, keyed ? gameKey : null);
            if (!Arrays.equals(hash, expectedHash))
                throw new BadSaveException("hash mismatch (wrong game key or mode)");
        }

        // Nonce: the seed, XORed with the game key, through the mode's key.
        byte[] seed = Arrays.copyOfRange(buffer, 0, 16);
        if (keyed) xor(seed, gameKey);
        final byte[] typeIn = mode == 1 ? null : (mode == 3 ? KEY_19AC : KEY_19DC);
        final byte[] typeOut = mode == 1 ? null : (mode == 3 ? KEY_199C : KEY_19CC);
        if (typeIn != null) xor(seed, typeIn);
        byte[] nonce = aesDecryptBlock(mode == 1 ? KIRK_04 : mode == 3 ? KIRK_0E : KIRK_12, seed);
        if (typeOut != null) xor(nonce, typeOut);

        // Keystream: CBC decryption of the counter blocks, counters from 1.
        final int dataLength = aligned - 16;
        final byte[] counters = new byte[dataLength];
        for (int block = 0, offset = 0; offset < dataLength; block++, offset += 16) {
            System.arraycopy(nonce, 0, counters, offset, 12);
            putLe32(counters, offset + 12, block + 1);
        }
        byte[] stream = aesCbcDecrypt(mode == 1 ? KIRK_53 : mode == 3 ? KIRK_57 : KIRK_64, counters);
        byte[] plain = Arrays.copyOfRange(buffer, 16, aligned);
        xor(plain, stream);
        return Arrays.copyOf(plain, file.length - 16);
    }

    // The PARAM.SFO file hash: CMAC under the mode's KIRK key, mixed with the
    // mode constant and the game key and encrypted once more.
    private static byte[] fileHash(byte[] encrypted, int mode, byte[] gameKey) throws BadSaveException {
        final byte[] key = mode == 1 ? KIRK_03 : mode == 3 ? KIRK_0C : KIRK_10;
        byte[] mac = cmac(key, encrypted);
        if (mode == 3) xor(mac, HASH_198C);
        else if (mode == 5) xor(mac, HASH_19BC);
        if (gameKey != null) {
            xor(mac, gameKey);
            mac = aesEncryptBlock(key, mac);
        }
        return mac;
    }

    private static byte[] cmac(byte[] key, byte[] message) throws BadSaveException {
        byte[] l = aesEncryptBlock(key, new byte[16]);
        byte[] k1 = doubleBlock(l);
        int blocks = Math.max(1, (message.length + 15) / 16);
        boolean complete = message.length != 0 && message.length % 16 == 0;
        byte[] last = new byte[16];
        int lastOffset = (blocks - 1) * 16;
        int lastLength = message.length - lastOffset;
        System.arraycopy(message, lastOffset, last, 0, lastLength);
        if (complete) {
            xor(last, k1);
        } else {
            last[lastLength] = (byte) 0x80;
            xor(last, doubleBlock(k1));
        }
        byte[] input = new byte[blocks * 16];
        System.arraycopy(message, 0, input, 0, lastOffset);
        System.arraycopy(last, 0, input, lastOffset, 16);
        byte[] chained = aesCbcEncrypt(key, input);
        return Arrays.copyOfRange(chained, chained.length - 16, chained.length);
    }

    private static byte[] doubleBlock(byte[] in) {
        byte[] out = new byte[16];
        for (int i = 0; i < 15; i++) out[i] = (byte) ((in[i] << 1) | ((in[i + 1] & 0xFF) >>> 7));
        out[15] = (byte) (in[15] << 1);
        if ((in[0] & 0x80) != 0) out[15] ^= (byte) 0x87;
        return out;
    }

    private static byte[] aesEncryptBlock(byte[] key, byte[] block) throws BadSaveException {
        return aes(Cipher.ENCRYPT_MODE, "AES/ECB/NoPadding", key, block, null);
    }

    private static byte[] aesDecryptBlock(byte[] key, byte[] block) throws BadSaveException {
        return aes(Cipher.DECRYPT_MODE, "AES/ECB/NoPadding", key, block, null);
    }

    private static byte[] aesCbcEncrypt(byte[] key, byte[] data) throws BadSaveException {
        return aes(Cipher.ENCRYPT_MODE, "AES/CBC/NoPadding", key, data, new byte[16]);
    }

    private static byte[] aesCbcDecrypt(byte[] key, byte[] data) throws BadSaveException {
        return aes(Cipher.DECRYPT_MODE, "AES/CBC/NoPadding", key, data, new byte[16]);
    }

    private static byte[] aes(int op, String transform, byte[] key, byte[] data, byte[] iv)
            throws BadSaveException {
        try {
            Cipher cipher = Cipher.getInstance(transform);
            SecretKeySpec spec = new SecretKeySpec(key, "AES");
            if (iv != null) cipher.init(op, spec, new IvParameterSpec(iv));
            else cipher.init(op, spec);
            return cipher.doFinal(data);
        } catch (GeneralSecurityException e) {
            throw new BadSaveException("AES unavailable: " + e.getMessage());
        }
    }

    private static void xor(byte[] target, byte[] with) {
        for (int i = 0, n = Math.min(target.length, with.length); i < n; i++) target[i] ^= with[i];
    }

    private static void putLe32(byte[] out, int offset, int value) {
        out[offset] = (byte) value;
        out[offset + 1] = (byte) (value >>> 8);
        out[offset + 2] = (byte) (value >>> 16);
        out[offset + 3] = (byte) (value >>> 24);
    }

    static byte[] hex(String text) {
        byte[] out = new byte[text.length() / 2];
        for (int i = 0; i < out.length; i++)
            out[i] = (byte) Integer.parseInt(text.substring(2 * i, 2 * i + 2), 16);
        return out;
    }
}
