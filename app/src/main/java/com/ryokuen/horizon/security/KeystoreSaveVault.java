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
        final File genFile = new File(saveDir, slot + ".gen");

        try {
            long nextGeneration = readMonotonicGeneration(genFile) + 1L;
            if (nextGeneration <= 0L) {
                nextGeneration = 1L;
            }

            SecretKey key = getOrCreateMasterKey();
            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.ENCRYPT_MODE, key);
            byte[] aad = ("RYOKUEN_V2:" + slot + ":gen=" + nextGeneration).getBytes(StandardCharsets.UTF_8);
            cipher.updateAAD(aad);
            byte[] iv = cipher.getIV();
            if (iv == null || iv.length != GCM_IV_BYTES) {
                return false;
            }
            byte[] ciphertext = cipher.doFinal(plaintext);

            // Envelope v2: int version (4B) + long generation (8B) + iv (12B) + ciphertext+tag
            ByteBuffer blob = ByteBuffer.allocate(4 + 8 + iv.length + ciphertext.length);
            blob.putInt(2);
            blob.putLong(nextGeneration);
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
            boolean promoted = tmp.renameTo(primary);
            if (promoted) {
                writeMonotonicGeneration(genFile, nextGeneration);
            }
            return promoted;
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
        final File genFile = new File(saveDir, slot + ".gen");
        final long recordedGen = readMonotonicGeneration(genFile);

        // Allow primary at >= recordedGen; backup fallback allows >= (recordedGen - 1) for crash recovery
        byte[] data = tryDecryptFile(slot, primary, recordedGen);
        if (data != null) {
            return data;
        }
        long backupFloor = recordedGen > 1L ? (recordedGen - 1L) : 0L;
        return tryDecryptFile(slot, backup, backupFloor);
    }

    private long readMonotonicGeneration(File genFile) {
        if (!genFile.exists() || !genFile.isFile() || genFile.length() != 8L) {
            return 0L;
        }
        byte[] buf = new byte[8];
        try (FileInputStream fis = new FileInputStream(genFile)) {
            int n = fis.read(buf);
            if (n != 8) {
                return 0L;
            }
            long val = ByteBuffer.wrap(buf).getLong();
            return Math.max(val, 0L);
        } catch (IOException ignored) {
            return 0L;
        }
    }

    private void writeMonotonicGeneration(File genFile, long generation) {
        File tmpGen = new File(saveDir, genFile.getName() + ".tmp");
        try (FileOutputStream fos = new FileOutputStream(tmpGen, false)) {
            ByteBuffer bb = ByteBuffer.allocate(8);
            bb.putLong(generation);
            fos.write(bb.array());
            fos.flush();
            fos.getFD().sync();
        } catch (IOException ignored) {
            return;
        }
        //noinspection ResultOfMethodCallIgnored
        tmpGen.renameTo(genFile);
    }

    private byte[] tryDecryptFile(String slot, File file, long minAcceptedGeneration) {
        if (!file.exists() || !file.isFile() || file.length() <= (4 + GCM_IV_BYTES + 16) ||
                file.length() > (MAX_SAVE_FILE_BYTES + 96)) {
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
            byte[] aad;
            if (envelopeVersion == 2) {
                if (bb.remaining() <= (8 + GCM_IV_BYTES + 16)) {
                    return null;
                }
                long generation = bb.getLong();
                if (generation <= 0L || generation < minAcceptedGeneration) {
                    return null; // Reject anti-rollback violation fail-closed
                }
                aad = ("RYOKUEN_V2:" + slot + ":gen=" + generation).getBytes(StandardCharsets.UTF_8);
            } else if (envelopeVersion == 1 && minAcceptedGeneration == 0L) {
                // Backward-compatible legacy v1 decryption (only when no v2 generation floor exists)
                aad = ("RYOKUEN_V1:" + slot).getBytes(StandardCharsets.UTF_8);
            } else {
                return null;
            }

            byte[] iv = new byte[GCM_IV_BYTES];
            bb.get(iv);
            byte[] ciphertext = new byte[bb.remaining()];
            bb.get(ciphertext);

            SecretKey key = getOrCreateMasterKey();
            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(GCM_TAG_BITS, iv));
            cipher.updateAAD(aad);
            return cipher.doFinal(ciphertext);
        } catch (GeneralSecurityException | IOException e) {
            return null;
        }
    }
}
