package com.ryokuen.horizon.security;

import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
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
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.Signature;
import java.security.spec.NamedParameterSpec;

import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/**
 * Hardware-backed AEAD (AES-256-GCM) + Android 17 Hardware PQC (ML-DSA-65) Save Vault (Q60:A, Q66:A, Q68:A).
 *
 * Security invariants:
 * - Uses at most 2 fixed Android Keystore aliases ("ryokuen_save_kek_v1" AES-256-GCM and
 *   "ryokuen_save_pqc_sig_v1" ML-DSA-65 on Android 17+), respecting Android 17 per-app key limits.
 * - Prefers StrongBox hardware security module; gracefully falls back to TEE Keystore.
 * - Envelope v3 (Android 17+ hardware ML-DSA-65): signs canonical [version||gen||iv||cipherLen||ciphertext]
 *   and verifies PQC signature fail-closed BEFORE AES-GCM decryption.
 * - Envelope v2 (Android 16 fallback): AES-256-GCM with slot+generation AAD + AES-256-GCM authenticated
 *   "RGEN" v1 monotonic .gen floor (slot-bound AAD "RYOKUEN_GEN_V1:<slot>", fail-closed on .gen tamper,
 *   transparent backward-compatible migration from legacy 8-byte .gen files, Q110:A).
 * - Backward compatible read migration for v1/v2/v3 with atomic 2-generation backup fallback & tamper telemetry.
 */
public final class KeystoreSaveVault {
    private static final String KEYSTORE_PROVIDER = "AndroidKeyStore";
    private static final String MASTER_KEY_ALIAS = "ryokuen_save_kek_v1";
    private static final String PQC_SIGN_KEY_ALIAS = "ryokuen_save_pqc_sig_v1";
    private static final String PQC_ALGORITHM_NAME = "ML-DSA-65";
    private static final String CIPHER_ALGO = "AES/GCM/NoPadding";
    private static final int ANDROID_17_API_LEVEL = 37;
    private static final int GCM_TAG_BITS = 128;
    private static final int GCM_IV_BYTES = 12;
    private static final int MAX_SAVE_FILE_BYTES = 64 * 1024;
    private static final int MAX_PQC_SIGNATURE_BYTES = 8192;
    private static final int GEN_MAGIC_RGEN = 0x5247454E; // "RGEN" authenticated generation header (Q110:A)
    private static final int GEN_FORMAT_VERSION = 1;
    private static final int GEN_LEGACY_BYTES = 8;
    private static final int GEN_AUTH_BYTES = 4 + 4 + GCM_IV_BYTES + 8 + (GCM_TAG_BITS / 8); // 44B

    private static final class GenerationReadResult {
        final long generation;
        final boolean tampered;

        GenerationReadResult(long generation, boolean tampered) {
            this.generation = generation;
            this.tampered = tampered;
        }
    }

    /**
     * Pure AES-256-GCM authenticated monotonic generation codec ("RGEN" v1, 44 bytes) with slot-bound AAD.
     * Exposed package/public static for host JVM cryptographic self-verification without Android Keystore mocking.
     */
    public static byte[] encodeAuthenticatedGenerationBlob(String rawSlotName, long generation, SecretKey key)
            throws GeneralSecurityException {
        if (generation <= 0L || key == null) {
            throw new GeneralSecurityException("Invalid generation or key");
        }
        final String slot = sanitizeSlotName(rawSlotName);
        Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
        cipher.init(Cipher.ENCRYPT_MODE, key);
        byte[] aad = ("RYOKUEN_GEN_V1:" + slot).getBytes(StandardCharsets.UTF_8);
        cipher.updateAAD(aad);
        byte[] iv = cipher.getIV();
        if (iv == null || iv.length != GCM_IV_BYTES) {
            throw new GeneralSecurityException("Unexpected GCM IV length");
        }
        ByteBuffer plain = ByteBuffer.allocate(8);
        plain.putLong(generation);
        byte[] cipherAndTag = cipher.doFinal(plain.array());
        if (cipherAndTag.length != 8 + (GCM_TAG_BITS / 8)) {
            throw new GeneralSecurityException("Unexpected GCM ciphertext length");
        }
        ByteBuffer out = ByteBuffer.allocate(GEN_AUTH_BYTES);
        out.putInt(GEN_MAGIC_RGEN);
        out.putInt(GEN_FORMAT_VERSION);
        out.put(iv);
        out.put(cipherAndTag);
        return out.array();
    }

    /**
     * Decodes either authenticated "RGEN" v1 (44B, fail-closed AES-256-GCM with slot AAD) or legacy 8-byte .gen.
     * Throws GeneralSecurityException on any authentication failure, cross-slot replay, or malformed length.
     */
    public static long decodeAuthenticatedGenerationBlob(String rawSlotName, byte[] raw, SecretKey key)
            throws GeneralSecurityException {
        if (raw == null) {
            throw new GeneralSecurityException("Null generation blob");
        }
        final String slot = sanitizeSlotName(rawSlotName);
        if (raw.length == GEN_LEGACY_BYTES) {
            long legacyVal = ByteBuffer.wrap(raw).getLong();
            if (legacyVal <= 0L) {
                throw new GeneralSecurityException("Invalid legacy generation value");
            }
            return legacyVal;
        }
        if (raw.length != GEN_AUTH_BYTES || key == null) {
            throw new GeneralSecurityException("Malformed authenticated generation blob");
        }
        ByteBuffer bb = ByteBuffer.wrap(raw);
        int magic = bb.getInt();
        int version = bb.getInt();
        if (magic != GEN_MAGIC_RGEN || version != GEN_FORMAT_VERSION) {
            throw new GeneralSecurityException("Invalid RGEN header");
        }
        byte[] iv = new byte[GCM_IV_BYTES];
        bb.get(iv);
        byte[] cipherAndTag = new byte[bb.remaining()];
        bb.get(cipherAndTag);

        Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
        cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(GCM_TAG_BITS, iv));
        byte[] aad = ("RYOKUEN_GEN_V1:" + slot).getBytes(StandardCharsets.UTF_8);
        cipher.updateAAD(aad);
        byte[] plain = cipher.doFinal(cipherAndTag);
        if (plain.length != 8) {
            throw new GeneralSecurityException("Invalid decrypted generation payload length");
        }
        long val = ByteBuffer.wrap(plain).getLong();
        if (val <= 0L) {
            throw new GeneralSecurityException("Non-positive decrypted generation");
        }
        return val;
    }

    public static final class LoadResult {
        public final byte[] plaintext;
        public final boolean recoveredFromBackup;
        public final boolean tamperDetected;
        public final int envelopeVersion;

        public LoadResult(byte[] plaintext, boolean recoveredFromBackup, boolean tamperDetected, int envelopeVersion) {
            this.plaintext = plaintext;
            this.recoveredFromBackup = recoveredFromBackup;
            this.tamperDetected = tamperDetected;
            this.envelopeVersion = envelopeVersion;
        }
    }

    private static final class DecryptedBlob {
        final byte[] plaintext;
        final int version;

        DecryptedBlob(byte[] plaintext, int version) {
            this.plaintext = plaintext;
            this.version = version;
        }
    }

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
            return generateAesKey(hasStrongBox);
        } catch (StrongBoxUnavailableException e) {
            return generateAesKey(false);
        }
    }

    private SecretKey generateAesKey(boolean useStrongBox) throws GeneralSecurityException {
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

    private KeyPair getOrCreatePqcSigningKeyPair() {
        if (Build.VERSION.SDK_INT < ANDROID_17_API_LEVEL) {
            return null;
        }
        try {
            KeyStore ks = KeyStore.getInstance(KEYSTORE_PROVIDER);
            ks.load(null);
            if (ks.containsAlias(PQC_SIGN_KEY_ALIAS)) {
                KeyStore.Entry entry = ks.getEntry(PQC_SIGN_KEY_ALIAS, null);
                if (entry instanceof KeyStore.PrivateKeyEntry) {
                    KeyStore.PrivateKeyEntry pke = (KeyStore.PrivateKeyEntry) entry;
                    PublicKey pub = pke.getCertificate() != null ? pke.getCertificate().getPublicKey() : null;
                    if (pub != null && pke.getPrivateKey() != null) {
                        return new KeyPair(pub, pke.getPrivateKey());
                    }
                }
            }
            KeyPairGenerator kpg;
            try {
                kpg = KeyPairGenerator.getInstance(PQC_ALGORITHM_NAME, KEYSTORE_PROVIDER);
            } catch (GeneralSecurityException e) {
                kpg = KeyPairGenerator.getInstance("ML-DSA", KEYSTORE_PROVIDER);
            }
            KeyGenParameterSpec.Builder builder = new KeyGenParameterSpec.Builder(
                    PQC_SIGN_KEY_ALIAS,
                    KeyProperties.PURPOSE_SIGN | KeyProperties.PURPOSE_VERIFY)
                    .setAlgorithmParameterSpec(new NamedParameterSpec(PQC_ALGORITHM_NAME));
            kpg.initialize(builder.build());
            return kpg.generateKeyPair();
        } catch (GeneralSecurityException | IOException | RuntimeException ignored) {
            // Device hardware does not expose Android 17 ML-DSA-65 Keystore; gracefully fall back to Envelope v2
            return null;
        }
    }

    private PublicKey getExistingPqcPublicKey() {
        if (Build.VERSION.SDK_INT < ANDROID_17_API_LEVEL) {
            return null;
        }
        try {
            KeyStore ks = KeyStore.getInstance(KEYSTORE_PROVIDER);
            ks.load(null);
            if (!ks.containsAlias(PQC_SIGN_KEY_ALIAS)) {
                return null;
            }
            KeyStore.Entry entry = ks.getEntry(PQC_SIGN_KEY_ALIAS, null);
            if (entry instanceof KeyStore.PrivateKeyEntry) {
                KeyStore.PrivateKeyEntry pke = (KeyStore.PrivateKeyEntry) entry;
                return pke.getCertificate() != null ? pke.getCertificate().getPublicKey() : null;
            }
            return null;
        } catch (GeneralSecurityException | IOException | RuntimeException ignored) {
            return null;
        }
    }

    private byte[] trySignMldsa65(PrivateKey privateKey, byte[] data, int offset, int length) {
        try {
            Signature sig = Signature.getInstance(PQC_ALGORITHM_NAME);
            sig.initSign(privateKey);
            sig.update(data, offset, length);
            return sig.sign();
        } catch (GeneralSecurityException | RuntimeException ignored) {
            return null;
        }
    }

    private boolean verifyMldsa65(PublicKey publicKey, byte[] data, int offset, int length, byte[] signatureBytes) {
        if (publicKey == null || signatureBytes == null || signatureBytes.length == 0) {
            return false;
        }
        try {
            Signature sig = Signature.getInstance(PQC_ALGORITHM_NAME);
            sig.initVerify(publicKey);
            sig.update(data, offset, length);
            return sig.verify(signatureBytes);
        } catch (GeneralSecurityException | RuntimeException ignored) {
            return false;
        }
    }

    public boolean isHardwarePqcAvailable() {
        return getOrCreatePqcSigningKeyPair() != null;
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
            SecretKey key = getOrCreateMasterKey();
            GenerationReadResult genRes = readMonotonicGeneration(slot, genFile, key);
            long baseGeneration = (genRes.tampered || genRes.generation >= Long.MAX_VALUE - 1L)
                    ? 0L
                    : genRes.generation;
            long nextGeneration = baseGeneration + 1L;
            if (nextGeneration <= 0L) {
                nextGeneration = 1L;
            }

            KeyPair pqcKeyPair = getOrCreatePqcSigningKeyPair();
            boolean useV3Pqc = (pqcKeyPair != null);
            int targetVersion = useV3Pqc ? 3 : 2;

            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.ENCRYPT_MODE, key);
            String aadPrefix = useV3Pqc ? "RYOKUEN_V3:" : "RYOKUEN_V2:";
            byte[] aad = (aadPrefix + slot + ":gen=" + nextGeneration).getBytes(StandardCharsets.UTF_8);
            cipher.updateAAD(aad);
            byte[] iv = cipher.getIV();
            if (iv == null || iv.length != GCM_IV_BYTES) {
                return false;
            }
            byte[] ciphertext = cipher.doFinal(plaintext);

            byte[] outputBytes;
            if (useV3Pqc) {
                // Canonical signed prefix: version(4) + generation(8) + iv(12) + cipherLen(4) + ciphertext
                int signedLen = 4 + 8 + iv.length + 4 + ciphertext.length;
                ByteBuffer prefixBuf = ByteBuffer.allocate(signedLen);
                prefixBuf.putInt(targetVersion);
                prefixBuf.putLong(nextGeneration);
                prefixBuf.put(iv);
                prefixBuf.putInt(ciphertext.length);
                prefixBuf.put(ciphertext);
                byte[] prefixArr = prefixBuf.array();

                byte[] pqcSig = trySignMldsa65(pqcKeyPair.getPrivate(), prefixArr, 0, prefixArr.length);
                if (pqcSig != null && pqcSig.length > 0 && pqcSig.length <= MAX_PQC_SIGNATURE_BYTES) {
                    ByteBuffer v3Blob = ByteBuffer.allocate(prefixArr.length + 4 + pqcSig.length);
                    v3Blob.put(prefixArr);
                    v3Blob.putInt(pqcSig.length);
                    v3Blob.put(pqcSig);
                    outputBytes = v3Blob.array();
                } else {
                    // Signing failed unexpectedly; re-encrypt cleanly as Envelope v2
                    return saveAtomicV2Fallback(slot, nextGeneration, plaintext, key, primary, backup, tmp, genFile);
                }
            } else {
                // Envelope v2: int version (4B) + long generation (8B) + iv (12B) + ciphertext+tag
                ByteBuffer v2Blob = ByteBuffer.allocate(4 + 8 + iv.length + ciphertext.length);
                v2Blob.putInt(2);
                v2Blob.putLong(nextGeneration);
                v2Blob.put(iv);
                v2Blob.put(ciphertext);
                outputBytes = v2Blob.array();
            }

            return commitBlobAtomic(slot, key, outputBytes, nextGeneration, primary, backup, tmp, genFile);
        } catch (GeneralSecurityException | IOException e) {
            if (tmp.exists()) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
            return false;
        }
    }

    private boolean saveAtomicV2Fallback(String slot, long nextGeneration, byte[] plaintext, SecretKey key,
                                         File primary, File backup, File tmp, File genFile)
            throws GeneralSecurityException, IOException {
        Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
        cipher.init(Cipher.ENCRYPT_MODE, key);
        byte[] aad = ("RYOKUEN_V2:" + slot + ":gen=" + nextGeneration).getBytes(StandardCharsets.UTF_8);
        cipher.updateAAD(aad);
        byte[] iv = cipher.getIV();
        if (iv == null || iv.length != GCM_IV_BYTES) {
            return false;
        }
        byte[] ciphertext = cipher.doFinal(plaintext);
        ByteBuffer v2Blob = ByteBuffer.allocate(4 + 8 + iv.length + ciphertext.length);
        v2Blob.putInt(2);
        v2Blob.putLong(nextGeneration);
        v2Blob.put(iv);
        v2Blob.put(ciphertext);
        return commitBlobAtomic(slot, key, v2Blob.array(), nextGeneration, primary, backup, tmp, genFile);
    }

    private boolean commitBlobAtomic(String slot, SecretKey key, byte[] blobBytes, long nextGeneration,
                                     File primary, File backup, File tmp, File genFile) throws IOException {
        try (FileOutputStream fos = new FileOutputStream(tmp, false)) {
            fos.write(blobBytes);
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
            writeMonotonicGeneration(slot, genFile, nextGeneration, key);
        }
        return promoted;
    }

    public byte[] loadWithFallback(String rawSlotName) {
        return loadWithDiagnostics(rawSlotName).plaintext;
    }

    public LoadResult loadWithDiagnostics(String rawSlotName) {
        final String slot = sanitizeSlotName(rawSlotName);
        final File primary = new File(saveDir, slot + ".ryks");
        final File backup = new File(saveDir, slot + ".ryks.bak");
        final File genFile = new File(saveDir, slot + ".gen");

        final SecretKey key;
        try {
            key = getOrCreateMasterKey();
        } catch (GeneralSecurityException | IOException e) {
            boolean anyExisted = (primary.exists() && primary.isFile()) || (backup.exists() && backup.isFile());
            return new LoadResult(null, false, anyExisted, 0);
        }

        final GenerationReadResult genRes = readMonotonicGeneration(slot, genFile, key);
        if (genRes.tampered) {
            // Fail-closed: tampered .gen counter rejects both primary & backup to defeat rollback floor erasure (Q110:A)
            return new LoadResult(null, false, true, 0);
        }
        final long recordedGen = genRes.generation;

        final boolean primaryExisted = primary.exists() && primary.isFile();
        DecryptedBlob primaryBlob = tryDecryptFile(slot, primary, recordedGen);
        if (primaryBlob != null) {
            return new LoadResult(primaryBlob.plaintext, false, false, primaryBlob.version);
        }

        long backupFloor = recordedGen > 1L ? (recordedGen - 1L) : 0L;
        DecryptedBlob backupBlob = tryDecryptFile(slot, backup, backupFloor);
        if (backupBlob != null) {
            return new LoadResult(backupBlob.plaintext, true, primaryExisted, backupBlob.version);
        }

        boolean anyExisted = primaryExisted || (backup.exists() && backup.isFile());
        return new LoadResult(null, false, anyExisted, 0);
    }

    private GenerationReadResult readMonotonicGeneration(String slot, File genFile, SecretKey key) {
        if (!genFile.exists()) {
            return new GenerationReadResult(0L, false);
        }
        if (!genFile.isFile()) {
            return new GenerationReadResult(Long.MAX_VALUE, true);
        }
        final long fileLen = genFile.length();
        if (fileLen != GEN_LEGACY_BYTES && fileLen != GEN_AUTH_BYTES) {
            return new GenerationReadResult(Long.MAX_VALUE, true);
        }
        byte[] buf = new byte[(int) fileLen];
        try (FileInputStream fis = new FileInputStream(genFile)) {
            int total = 0;
            while (total < buf.length) {
                int n = fis.read(buf, total, buf.length - total);
                if (n < 0) {
                    return new GenerationReadResult(Long.MAX_VALUE, true);
                }
                total += n;
            }
            long val = decodeAuthenticatedGenerationBlob(slot, buf, key);
            if (fileLen == GEN_LEGACY_BYTES) {
                // Transparently migrate legacy unauthenticated 8-byte .gen to AES-256-GCM RGEN v1 on disk (Q110:A)
                writeMonotonicGeneration(slot, genFile, val, key);
            }
            return new GenerationReadResult(val, false);
        } catch (GeneralSecurityException | IOException ignored) {
            return new GenerationReadResult(Long.MAX_VALUE, true);
        }
    }

    private void writeMonotonicGeneration(String slot, File genFile, long generation, SecretKey key) {
        File tmpGen = new File(saveDir, genFile.getName() + ".tmp");
        try {
            byte[] encoded = encodeAuthenticatedGenerationBlob(slot, generation, key);
            try (FileOutputStream fos = new FileOutputStream(tmpGen, false)) {
                fos.write(encoded);
                fos.flush();
                fos.getFD().sync();
            }
        } catch (GeneralSecurityException | IOException ignored) {
            if (tmpGen.exists()) {
                //noinspection ResultOfMethodCallIgnored
                tmpGen.delete();
            }
            return;
        }
        //noinspection ResultOfMethodCallIgnored
        tmpGen.renameTo(genFile);
    }

    private DecryptedBlob tryDecryptFile(String slot, File file, long minAcceptedGeneration) {
        if (!file.exists() || !file.isFile() || file.length() <= (4 + GCM_IV_BYTES + 16) ||
                file.length() > (MAX_SAVE_FILE_BYTES + MAX_PQC_SIGNATURE_BYTES + 128)) {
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
            byte[] iv = new byte[GCM_IV_BYTES];
            byte[] ciphertext;

            if (envelopeVersion == 3) {
                if (bb.remaining() <= (8 + GCM_IV_BYTES + 4 + 16 + 4)) {
                    return null;
                }
                long generation = bb.getLong();
                if (generation <= 0L || generation < minAcceptedGeneration) {
                    return null;
                }
                bb.get(iv);
                int cipherLen = bb.getInt();
                if (cipherLen <= 16 || cipherLen > (MAX_SAVE_FILE_BYTES + 64) || bb.remaining() < cipherLen + 4) {
                    return null;
                }
                ciphertext = new byte[cipherLen];
                bb.get(ciphertext);
                int signedPrefixEnd = bb.position();
                int sigLen = bb.getInt();
                if (sigLen <= 0 || sigLen > MAX_PQC_SIGNATURE_BYTES || bb.remaining() != sigLen) {
                    return null;
                }
                byte[] sigBytes = new byte[sigLen];
                bb.get(sigBytes);

                // Fail-closed hardware ML-DSA-65 signature verification BEFORE decrypting ciphertext
                PublicKey pqcPub = getExistingPqcPublicKey();
                if (!verifyMldsa65(pqcPub, raw, 0, signedPrefixEnd, sigBytes)) {
                    return null;
                }
                aad = ("RYOKUEN_V3:" + slot + ":gen=" + generation).getBytes(StandardCharsets.UTF_8);
            } else if (envelopeVersion == 2) {
                if (bb.remaining() <= (8 + GCM_IV_BYTES + 16)) {
                    return null;
                }
                long generation = bb.getLong();
                if (generation <= 0L || generation < minAcceptedGeneration) {
                    return null; // Reject anti-rollback violation fail-closed
                }
                bb.get(iv);
                ciphertext = new byte[bb.remaining()];
                bb.get(ciphertext);
                aad = ("RYOKUEN_V2:" + slot + ":gen=" + generation).getBytes(StandardCharsets.UTF_8);
            } else if (envelopeVersion == 1 && minAcceptedGeneration == 0L) {
                // Backward-compatible legacy v1 decryption (only when no v2/v3 generation floor exists)
                bb.get(iv);
                ciphertext = new byte[bb.remaining()];
                bb.get(ciphertext);
                aad = ("RYOKUEN_V1:" + slot).getBytes(StandardCharsets.UTF_8);
            } else {
                return null;
            }

            SecretKey key = getOrCreateMasterKey();
            Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
            cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(GCM_TAG_BITS, iv));
            cipher.updateAAD(aad);
            byte[] plain = cipher.doFinal(ciphertext);
            return new DecryptedBlob(plain, envelopeVersion);
        } catch (GeneralSecurityException | IOException e) {
            return null;
        }
    }
}
