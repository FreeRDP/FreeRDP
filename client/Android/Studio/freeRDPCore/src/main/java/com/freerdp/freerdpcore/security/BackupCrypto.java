/*
   Secure backup encryption/decryption (AES-256-GCM with PBKDF2 key derivation)

   Copyright 2026 Ibrahim Sevinc <ibrahim.sevinc.mail@gmail.com>

   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.security;

import android.util.Base64;

import org.json.JSONException;
import org.json.JSONObject;

import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.SecureRandom;
import java.security.spec.KeySpec;

import javax.crypto.Cipher;
import javax.crypto.SecretKey;
import javax.crypto.SecretKeyFactory;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.PBEKeySpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Encrypts and decrypts backup payloads with AES-256-GCM using a key derived from the user
 * password via PBKDF2-HmacSHA256. The encrypted payload is wrapped in a versioned JSON
 * envelope that is self-describing and portable across devices; no device keystore data is
 * embedded, the envelope only contains the random salt and IV needed to re-derive the key.
 */
public final class BackupCrypto
{
	/** Envelope format version written by this build. */
	public static final int FORMAT_VERSION = 1;

	/** PBKDF2 iteration count (OWASP 2023 recommendation for PBKDF2-HmacSHA256). */
	private static final int PBKDF2_ITERATIONS = 210000;

	/** Salt length in bytes. */
	private static final int SALT_LENGTH = 16;

	/** GCM nonce length in bytes, recommended 12. */
	private static final int IV_LENGTH = 12;

	/** GCM tag length in bits. */
	private static final int TAG_LENGTH_BITS = 128;

	/** Derived key length in bits. */
	private static final int KEY_LENGTH_BITS = 256;

	/** Minimum accepted password length; must match the UI validation. */
	public static final int MIN_PASSWORD_LENGTH = 8;

	private static final String ENVELOPE_FIELD_VERSION = "version";
	private static final String ENVELOPE_FIELD_KDF = "kdf";
	private static final String ENVELOPE_FIELD_ITERATIONS = "iterations";
	private static final String ENVELOPE_FIELD_SALT = "salt";
	private static final String ENVELOPE_FIELD_IV = "iv";
	private static final String ENVELOPE_FIELD_DATA = "data";

	private static final String KDF_PBKDF2_SHA256 = "PBKDF2-HmacSHA256";

	private BackupCrypto()
	{
	}

	/**
	 * Encrypts the given payload and wraps it in the versioned JSON envelope.
	 *
	 * @param payload  plaintext bytes to protect, never empty
	 * @param password user password, at least {@link #MIN_PASSWORD_LENGTH} characters
	 * @return envelope JSON as UTF-8 bytes, ready to be written to the backup file
	 * @throws BackupCryptoException on encryption or envelope creation failure
	 */
	public static byte[] encrypt(byte[] payload, char[] password) throws BackupCryptoException
	{
		if (payload == null || payload.length == 0)
			throw new BackupCryptoException("Empty backup payload");
		if (password == null || password.length < MIN_PASSWORD_LENGTH)
			throw new BackupCryptoException("Password too short");

		try
		{
			SecureRandom random = new SecureRandom();
			byte[] salt = new byte[SALT_LENGTH];
			random.nextBytes(salt);
			byte[] iv = new byte[IV_LENGTH];
			random.nextBytes(iv);

			SecretKey key = deriveKey(password, salt, PBKDF2_ITERATIONS);

			Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
			cipher.init(Cipher.ENCRYPT_MODE, key, new GCMParameterSpec(TAG_LENGTH_BITS, iv));
			byte[] cipherText = cipher.doFinal(payload);

			JSONObject envelope = new JSONObject();
			envelope.put(ENVELOPE_FIELD_VERSION, FORMAT_VERSION);
			envelope.put(ENVELOPE_FIELD_KDF, KDF_PBKDF2_SHA256);
			envelope.put(ENVELOPE_FIELD_ITERATIONS, PBKDF2_ITERATIONS);
			envelope.put(ENVELOPE_FIELD_SALT, encode(salt));
			envelope.put(ENVELOPE_FIELD_IV, encode(iv));
			envelope.put(ENVELOPE_FIELD_DATA, encode(cipherText));
			return envelope.toString().getBytes(StandardCharsets.UTF_8);
		}
		catch (GeneralSecurityException e)
		{
			throw new BackupCryptoException("Encryption failed", e);
		}
		catch (JSONException e)
		{
			throw new BackupCryptoException("Envelope creation failed", e);
		}
	}

	/**
	 * Parses, validates and decrypts a backup envelope. The envelope is fully validated
	 * (version, KDF, iteration count, salt, IV, payload) before any decryption happens.
	 *
	 * @param envelope envelope JSON as produced by {@link #encrypt(byte[], char[])}
	 * @param password user password, at least {@link #MIN_PASSWORD_LENGTH} characters
	 * @return decrypted plaintext payload bytes
	 * @throws BackupCryptoException on malformed envelope or wrong password
	 */
	public static byte[] decrypt(byte[] envelope, char[] password) throws BackupCryptoException
	{
		if (envelope == null || envelope.length == 0)
			throw new BackupCryptoException("Empty backup file");
		if (password == null || password.length < MIN_PASSWORD_LENGTH)
			throw new BackupCryptoException("Password too short");

		JSONObject root;
		try
		{
			root = new JSONObject(new String(envelope, StandardCharsets.UTF_8));
		}
		catch (JSONException e)
		{
			throw new BackupCryptoException("Not a valid backup file", e);
		}

		int version = root.optInt(ENVELOPE_FIELD_VERSION, -1);
		if (version != FORMAT_VERSION)
			throw new BackupCryptoException("Unsupported backup version: " + version);

		String kdf = root.optString(ENVELOPE_FIELD_KDF, "");
		if (!KDF_PBKDF2_SHA256.equals(kdf))
			throw new BackupCryptoException("Unsupported key derivation: " + kdf);

		int iterations = root.optInt(ENVELOPE_FIELD_ITERATIONS, -1);
		if (iterations < 1)
			throw new BackupCryptoException("Invalid iteration count");

		byte[] salt = decode(root, ENVELOPE_FIELD_SALT);
		byte[] iv = decode(root, ENVELOPE_FIELD_IV);
		byte[] cipherText = decode(root, ENVELOPE_FIELD_DATA);
		if (salt.length != SALT_LENGTH)
			throw new BackupCryptoException("Invalid salt length");
		if (iv.length != IV_LENGTH)
			throw new BackupCryptoException("Invalid nonce length");
		if (cipherText.length == 0)
			throw new BackupCryptoException("Invalid payload");

		try
		{
			SecretKey key = deriveKey(password, salt, iterations);
			Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
			cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(TAG_LENGTH_BITS, iv));
			return cipher.doFinal(cipherText);
		}
		catch (GeneralSecurityException e)
		{
			// AEADBadTagException lands here: wrong password or corrupted file.
			throw new BackupCryptoException("Wrong password or corrupted backup file", e);
		}
	}

	private static SecretKey deriveKey(char[] password, byte[] salt, int iterations)
	        throws GeneralSecurityException
	{
		SecretKeyFactory factory = SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256");
		KeySpec spec = new PBEKeySpec(password, salt, iterations, KEY_LENGTH_BITS);
		SecretKey tmp = factory.generateSecret(spec);
		return new SecretKeySpec(tmp.getEncoded(), "AES");
	}

	private static String encode(byte[] value)
	{
		return Base64.encodeToString(value, Base64.NO_WRAP);
	}

	private static byte[] decode(JSONObject root, String field) throws BackupCryptoException
	{
		String value = root.optString(field, "");
		if (value.isEmpty())
			throw new BackupCryptoException("Missing envelope field: " + field);
		try
		{
			return Base64.decode(value, Base64.NO_WRAP);
		}
		catch (IllegalArgumentException e)
		{
			throw new BackupCryptoException("Malformed envelope field: " + field, e);
		}
	}

	/** Raised on any backup crypto failure; message is user presentable. */
	public static class BackupCryptoException extends Exception
	{
		public BackupCryptoException(String message)
		{
			super(message);
		}

		public BackupCryptoException(String message, Throwable cause)
		{
			super(message, cause);
		}
	}
}
