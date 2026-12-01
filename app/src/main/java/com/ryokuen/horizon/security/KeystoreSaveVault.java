package com.ryokuen.horizon.security;

import android.content.Context;
import android.content.pm.PackageManager;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.security.keystore.StrongBoxUnavailableException;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.KeyStore;

import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/**
 * Hardware-backed AEAD (AES-256-GCM) save storage with atomic 2-generation rollback.
 *
 * Security invariants:
 * - Reuses a single fixed Android Keystore alias ("ryokuen_save_kek_v1") so Android 17's
 *   per-app Keystore key count limit is never breached.
 * - Prefers StrongBox hardware security module; gracefully falls back to TEE Keystore.
 * - Binds schema version + slot name via GCM AAD to prevent cross-slot replay/tampering.
 * - Atomic write protocol: write temp -> fsync -> rotate current to .bak -> rename temp.
 */
public final class KeystoreSaveVault {
    private static final String KEYSTORE_PROVIDER = "AndroidKeyStore";
    private static final String MASTER_KEY_ALIAS = "ryokuen_save_kek_v1";
    private static final String CIPHER_ALGO = "AES/GCM/NoPadding";
    private static final int GCM_TAG_BITS = 128;
    private static final int GCM_IV_BYTES = 12;
    private static final int MAX_SAVE_FILE_BYTES = 64 * 1024;

    private final Context appContext;
    private final File saveDir;

    public KeystoreSaveVault(Context context) {
        this.appContext = context.getApplicationContext();
        this.saveDir = new File(appContext.getFilesDir(), "saves");
        if (!this.saveDir.exists()) {
            //noinspection ResultOfMethodCallIgnored
            this.saveDir.mkdirs();
        }
    }

    private SecretKey getOrCreateMasterKey() throws GeneralSecurityException, IOException {
        KeyStore ks = KeyStore.getInstance(KEYSTORE_PROVIDER);
        ks.load(null);
        if (ks.containsAlias(MASTER_KEY_ALIAS)) {
            KeyStore.Entry entry = ks.getEntry(MASTER_KEY_ALIAS, null);
            if (entry instanceof KeyStore.SecretKeyEntry) {
                return ((KeyStore.SecretKeyEntry) entry).getSecretKey();
            }
        }

        boolean hasStrongBox = appContext.getPackageManager()
                .hasSystemFeature(PackageManager.FEATURE_STRONGBOX_KEYSTORE);
        try {
            return generateKey(hasStrongBox);
        } catch (StrongBoxUnavailableException e) {
            return generateKey(false);
        }
    }

    private SecretKey generateKey(boolean useStrongBox) throws GeneralSecurityException {
        KeyGenerator kg = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE_PROVIDER);
        KeyGenParameterSpec.Builder spec = new KeyGenParameterSpec.Builder(
                MASTER_KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .setIsStrongBoxBacked(useStrongBox);
        kg.init(spec.build());
        return kg.generateKey();
    }

    private static String sanitizeSlotName(String slotName) {
        if (slotName == null || slotName.isEmpty() || slotName.length() > 32) {
            throw new IllegalArgumentException("Invalid slot name length");
        }
        for (int i = 0; i < slotName.length(); i++) {
            char c = slotName.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            if (!ok) {
                throw new IllegalArgumentException("Invalid character in slot name");
            }
        }
        return slotName;
    }

    public boolean saveAtomic(String rawSlotName, byte[] plaintext) {
        if (plaintext == null || plaintext.length == 0 || plaintext.length > MAX_SAVE_FILE_BYTES) {
            return false;
        }
        final String slot = sanitizeSlotName(rawSlotName);
        final File primary = new File(saveDir, slot + ".ryks");
        final File backup = new File(saveDir, slot + ".ryks.bak");
        final File tmp = new File(saveDir, slot + ".ryks.tmp");

        try {
            SecretKey key = getOrCreateMasterKey();
            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.ENCRYPT_MODE, key);
            byte[] aad = ("RYOKUEN_V1:" + slot).getBytes(StandardCharsets.UTF_8);
            cipher.updateAAD(aad);
            byte[] iv = cipher.getIV();
            if (iv == null || iv.length != GCM_IV_BYTES) {
                return false;
            }
            byte[] ciphertext = cipher.doFinal(plaintext);

            ByteBuffer blob = ByteBuffer.allocate(4 + iv.length + ciphertext.length);
            blob.putInt(1); // Envelope format v1
            blob.put(iv);
            blob.put(ciphertext);

            try (FileOutputStream fos = new FileOutputStream(tmp, false)) {
                fos.write(blob.array());
                fos.flush();
                fos.getFD().sync();
            }

            if (primary.exists()) {
                if (backup.exists()) {
                    //noinspection ResultOfMethodCallIgnored
                    backup.delete();
                }
                //noinspection ResultOfMethodCallIgnored
                primary.renameTo(backup);
            }
            return tmp.renameTo(primary);
        } catch (GeneralSecurityException | IOException e) {
            if (tmp.exists()) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
            return false;
        }
    }

    public byte[] loadWithFallback(String rawSlotName) {
        final String slot = sanitizeSlotName(rawSlotName);
        final File primary = new File(saveDir, slot + ".ryks");
        final File backup = new File(saveDir, slot + ".ryks.bak");

        byte[] data = tryDecryptFile(slot, primary);
        if (data != null) {
            return data;
        }
        return tryDecryptFile(slot, backup);
    }

    private byte[] tryDecryptFile(String slot, File file) {
        if (!file.exists() || !file.isFile() || file.length() <= (4 + GCM_IV_BYTES + 16) ||
                file.length() > (MAX_SAVE_FILE_BYTES + 64)) {
            return null;
        }
        try {
            byte[] raw = new byte[(int) file.length()];
            try (FileInputStream fis = new FileInputStream(file)) {
                int readTotal = 0;
                while (readTotal < raw.length) {
                    int n = fis.read(raw, readTotal, raw.length - readTotal);
                    if (n < 0) {
                        return null;
                    }
                    readTotal += n;
                }
            }
            ByteBuffer bb = ByteBuffer.wrap(raw);
            int envelopeVersion = bb.getInt();
            if (envelopeVersion != 1) {
                return null;
            }
            byte[] iv = new byte[GCM_IV_BYTES];
            bb.get(iv);
            byte[] ciphertext = new byte[bb.remaining()];
            bb.get(ciphertext);

            SecretKey key = getOrCreateMasterKey();
            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(GCM_TAG_BITS, iv));
            cipher.updateAAD(("RYOKUEN_V1:" + slot).getBytes(StandardCharsets.UTF_8));
            return cipher.doFinal(ciphertext);
        } catch (GeneralSecurityException | IOException e) {
            return null;
        }
    }
}
