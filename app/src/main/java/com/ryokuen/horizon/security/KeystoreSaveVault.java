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
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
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
    private static final String GEN_PRIMARY_AAD_PREFIX = "RYOKUEN_GEN_V1:";
    private static final String GEN_BACKUP_AAD_PREFIX = "RYOKUEN_GEN_BAK_V1:";

    public static final class GenerationReadResult {
        public final long generation;
        public final boolean tampered;
        public final boolean migratedLegacy;

        public GenerationReadResult(long generation, boolean tampered, boolean migratedLegacy) {
            this.generation = generation;
            this.tampered = tampered;
            this.migratedLegacy = migratedLegacy;
        }
    }

    /**
     * Pure AES-256-GCM authenticated monotonic generation codec ("RGEN" v1, 44 bytes) with slot-bound AAD.
     * Exposed public static for host JVM cryptographic self-verification without Android Keystore mocking.
     */
    public static byte[] encodeAuthenticatedGenerationBlob(String rawSlotName, long generation, SecretKey key)
            throws GeneralSecurityException {
        return encodeAuthenticatedGenerationBlobWithPrefix(rawSlotName, generation, key, GEN_PRIMARY_AAD_PREFIX);
    }

    private static byte[] encodeAuthenticatedGenerationBlobWithPrefix(
            String rawSlotName, long generation, SecretKey key, String aadPrefix)
            throws GeneralSecurityException {
        if (generation <= 0L || key == null || aadPrefix == null) {
            throw new GeneralSecurityException("Invalid generation or key");
        }
        final String slot = sanitizeSlotName(rawSlotName);
        Cipher cipher = Cipher.getInstance(CIPHER_ALGO);
        cipher.init(Cipher.ENCRYPT_MODE, key);
        byte[] aad = (aadPrefix + slot).getBytes(StandardCharsets.UTF_8);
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
        sanitizeSlotName(rawSlotName);
        if (raw.length == GEN_LEGACY_BYTES) {
            long legacyVal = ByteBuffer.wrap(raw).getLong();
            if (legacyVal <= 0L) {
                throw new GeneralSecurityException("Invalid legacy generation value");
            }
            return legacyVal;
        }
        return decodeStrictAuthenticatedGenerationBlob(rawSlotName, raw, key, GEN_PRIMARY_AAD_PREFIX);
    }

    private static long decodeStrictAuthenticatedGenerationBlob(
            String rawSlotName, byte[] raw, SecretKey key, String aadPrefix)
            throws GeneralSecurityException {
        if (raw == null || raw.length != GEN_AUTH_BYTES || key == null || aadPrefix == null) {
            throw new GeneralSecurityException("Malformed authenticated generation blob");
        }
        final String slot = sanitizeSlotName(rawSlotName);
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
        byte[] aad = (aadPrefix + slot).getBytes(StandardCharsets.UTF_8);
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

    private static byte[] readExactBytes(File file, int expectedLen) throws IOException {
        if (!file.exists() || !file.isFile() || file.length() != expectedLen) {
            throw new IOException("Unexpected generation file length");
        }
        byte[] buf = new byte[expectedLen];
        try (FileInputStream fis = new FileInputStream(file)) {
            int total = 0;
            while (total < expectedLen) {
                int n = fis.read(buf, total, expectedLen - total);
                if (n < 0) {
                    throw new IOException("Truncated generation file");
                }
                total += n;
            }
        }
        return buf;
    }

    private static void syncDirectory(File dir) {
        if (dir == null || !dir.isDirectory()) {
            return;
        }
        try (FileChannel dirChannel = FileChannel.open(dir.toPath(), StandardOpenOption.READ)) {
            dirChannel.force(true);
        } catch (IOException | UnsupportedOperationException ignored) {
            // Best-effort directory fsync if underlying virtual FS rejects O_RDONLY directory channel
        }
    }

    private static void moveAtomicReplace(File src, File dst) throws IOException {
        try {
            Files.move(src.toPath(), dst.toPath(),
                    StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING);
        } catch (AtomicMoveNotSupportedException fallback) {
            Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }

    /**
     * Crash-consistent atomic write: writes and fsyncs a sibling .tmp file, atomically renames over target
     * without ever unlinking target first, and fsyncs the parent directory (Q132:A).
     */
    public static boolean atomicWriteWithDirectorySync(File dir, File target, byte[] bytes) {
        return writeAtomicBytes(dir, target, bytes);
    }

    private static boolean writeAtomicBytes(File dir, File target, byte[] bytes) {
        if (dir == null || target == null || bytes == null) {
            return false;
        }
        File tmpFile = new File(dir, target.getName() + ".tmp");
        try {
            try (FileOutputStream fos = new FileOutputStream(tmpFile, false)) {
                fos.write(bytes);
                fos.flush();
                fos.getFD().sync();
            }
            moveAtomicReplace(tmpFile, target);
            syncDirectory(dir);
            return true;
        } catch (IOException ignored) {
            if (tmpFile.exists()) {
                //noinspection ResultOfMethodCallIgnored
                tmpFile.delete();
            }
            return false;
        }
    }

    /**
     * Atomically writes both primary <slot>.gen (RYOKUEN_GEN_V1) and upgrade-lock sentinel <slot>.gen.bak
     * (RYOKUEN_GEN_BAK_V1) as 44-byte AES-256-GCM "RGEN" v1 blobs using the existing master key (Q115:A).
     */
    public static boolean writeAuthenticatedGenerationFloor(File dir, String rawSlotName, long generation, SecretKey key) {
        if (dir == null || generation <= 0L || key == null) {
            return false;
        }
        final String slot = sanitizeSlotName(rawSlotName);
        final File genFile = new File(dir, slot + ".gen");
        final File genBakFile = new File(dir, slot + ".gen.bak");
        try {
            byte[] primaryEncoded = encodeAuthenticatedGenerationBlobWithPrefix(slot, generation, key, GEN_PRIMARY_AAD_PREFIX);
            byte[] backupEncoded = encodeAuthenticatedGenerationBlobWithPrefix(slot, generation, key, GEN_BACKUP_AAD_PREFIX);
            boolean primaryOk = writeAtomicBytes(dir, genFile, primaryEncoded);
            boolean backupOk = primaryOk && writeAtomicBytes(dir, genBakFile, backupEncoded);
            return primaryOk && backupOk;
        } catch (GeneralSecurityException ignored) {
            return false;
        }
    }

    /**
     * Reads and enforces monotonic "RGEN" v1 format upgrade guard (Q115:A):
     * - Once <slot>.gen.bak exists, the slot is permanently locked to 44B authenticated "RGEN" v1;
     *   any downgrade to legacy 8B .gen, primary deletion, rollback (primary < bak), or AAD replay fails closed.
     * - On first read of a legacy 8B .gen (no .gen.bak yet), immediately upgrades BOTH .gen and .gen.bak to 44B RGEN v1.
     */
    public static GenerationReadResult readAndEnforceGenerationFloor(File dir, String rawSlotName, SecretKey key) {
        if (dir == null || key == null) {
            return new GenerationReadResult(Long.MAX_VALUE, true, false);
        }
        final String slot = sanitizeSlotName(rawSlotName);
        final File genFile = new File(dir, slot + ".gen");
        final File genBakFile = new File(dir, slot + ".gen.bak");
        final boolean primaryExists = genFile.exists();
        final boolean bakExists = genBakFile.exists();

        if (!primaryExists && !bakExists) {
            return new GenerationReadResult(0L, false, false);
        }

        if (bakExists) {
            // Slot has already upgraded to authenticated RGEN v1: reject legacy 8B downgrade or missing primary fail-closed
            try {
                byte[] bakBytes = readExactBytes(genBakFile, GEN_AUTH_BYTES);
                long bakGen = decodeStrictAuthenticatedGenerationBlob(slot, bakBytes, key, GEN_BACKUP_AAD_PREFIX);
                if (!primaryExists || !genFile.isFile() || genFile.length() != GEN_AUTH_BYTES) {
                    return new GenerationReadResult(Long.MAX_VALUE, true, false);
                }
                byte[] primaryBytes = readExactBytes(genFile, GEN_AUTH_BYTES);
                long primaryGen = decodeStrictAuthenticatedGenerationBlob(slot, primaryBytes, key, GEN_PRIMARY_AAD_PREFIX);
                if (primaryGen < bakGen) {
                    return new GenerationReadResult(Long.MAX_VALUE, true, false);
                }
                if (primaryGen > bakGen) {
                    // Self-heal crash split between primary .gen commit and .gen.bak sync
                    byte[] healedBak = encodeAuthenticatedGenerationBlobWithPrefix(slot, primaryGen, key, GEN_BACKUP_AAD_PREFIX);
                    writeAtomicBytes(dir, genBakFile, healedBak);
                }
                return new GenerationReadResult(primaryGen, false, false);
            } catch (GeneralSecurityException | IOException ignored) {
                return new GenerationReadResult(Long.MAX_VALUE, true, false);
            }
        }

        // No .gen.bak yet: inspect primary .gen
        if (!genFile.isFile()) {
            return new GenerationReadResult(Long.MAX_VALUE, true, false);
        }
        final long fileLen = genFile.length();
        try {
            if (fileLen == GEN_LEGACY_BYTES) {
                byte[] legacyBuf = readExactBytes(genFile, GEN_LEGACY_BYTES);
                long legacyVal = ByteBuffer.wrap(legacyBuf).getLong();
                if (legacyVal <= 0L) {
                    return new GenerationReadResult(Long.MAX_VALUE, true, false);
                }
                // Immediately upgrade legacy 8B .gen to authenticated 44B RGEN v1 + .gen.bak upgrade lock
                if (!writeAuthenticatedGenerationFloor(dir, slot, legacyVal, key)) {
                    return new GenerationReadResult(Long.MAX_VALUE, true, false);
                }
                return new GenerationReadResult(legacyVal, false, true);
            }
            if (fileLen == GEN_AUTH_BYTES) {
                byte[] primaryBuf = readExactBytes(genFile, GEN_AUTH_BYTES);
                long primaryVal = decodeStrictAuthenticatedGenerationBlob(slot, primaryBuf, key, GEN_PRIMARY_AAD_PREFIX);
                // Seal upgrade lock sentinel for pre-Phase-13 RGEN v1 slots
                byte[] bakEncoded = encodeAuthenticatedGenerationBlobWithPrefix(slot, primaryVal, key, GEN_BACKUP_AAD_PREFIX);
                if (!writeAtomicBytes(dir, genBakFile, bakEncoded)) {
                    return new GenerationReadResult(Long.MAX_VALUE, true, false);
                }
                return new GenerationReadResult(primaryVal, false, false);
            }
            return new GenerationReadResult(Long.MAX_VALUE, true, false);
        } catch (GeneralSecurityException | IOException ignored) {
            return new GenerationReadResult(Long.MAX_VALUE, true, false);
        }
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
        // Crash-consistent backup copy (Q132:A): write primary bytes to backup.tmp -> fsync -> ATOMIC_MOVE -> dir fsync.
        // Never unlinks primary or backup prior to replacement, eliminating zero-file power-loss windows.
        if (primary.exists() && primary.isFile()) {
            long prevLen = primary.length();
            int maxAllowed = MAX_SAVE_FILE_BYTES + MAX_PQC_SIGNATURE_BYTES + 128;
            if (prevLen > 0L && prevLen <= maxAllowed) {
                byte[] prevBytes = readExactBytes(primary, (int) prevLen);
                File backupTmp = new File(saveDir, backup.getName() + ".tmp");
                try {
                    try (FileOutputStream bfos = new FileOutputStream(backupTmp, false)) {
                        bfos.write(prevBytes);
                        bfos.flush();
                        bfos.getFD().sync();
                    }
                    moveAtomicReplace(backupTmp, backup);
                    syncDirectory(saveDir);
                } finally {
                    if (backupTmp.exists()) {
                        //noinspection ResultOfMethodCallIgnored
                        backupTmp.delete();
                    }
                }
            }
        }
        moveAtomicReplace(tmp, primary);
        syncDirectory(saveDir);
        return writeMonotonicGeneration(slot, genFile, nextGeneration, key);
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
        // Delegate to monotonic RGEN v1 upgrade-lock guard (enforces .gen + .gen.bak parity, Q115:A)
        File parentDir = (genFile != null && genFile.getParentFile() != null) ? genFile.getParentFile() : saveDir;
        return readAndEnforceGenerationFloor(parentDir, slot, key);
    }

    private boolean writeMonotonicGeneration(String slot, File genFile, long generation, SecretKey key) {
        File parentDir = (genFile != null && genFile.getParentFile() != null) ? genFile.getParentFile() : saveDir;
        return writeAuthenticatedGenerationFloor(parentDir, slot, generation, key);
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
