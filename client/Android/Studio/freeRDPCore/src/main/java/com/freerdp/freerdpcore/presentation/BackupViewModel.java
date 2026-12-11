/*
 * ViewModel for secure backup import/export — performs crypto, JSON serialization and database
 * operations on a background thread, reporting progress and results via LiveData.
 *
 * Copyright 2026 Ibrahim Sevinc <ibrahim.sevinc.mail@gmail.com>
 *
 * This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 * If a copy of the MPL was not distributed with this file, You can obtain one at
 * http://mozilla.org/MPL/2.0/.
 */

package com.freerdp.freerdpcore.presentation;

import android.app.Application;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.util.Log;

import androidx.annotation.NonNull;
import androidx.lifecycle.AndroidViewModel;
import androidx.lifecycle.LiveData;
import androidx.lifecycle.MutableLiveData;

import com.freerdp.freerdpcore.R;
import com.freerdp.freerdpcore.data.AppDatabase;
import com.freerdp.freerdpcore.data.BookmarkConverter;
import com.freerdp.freerdpcore.data.BookmarkEntity;
import com.freerdp.freerdpcore.domain.BookmarkBase;
import com.freerdp.freerdpcore.security.BackupCrypto;
import com.freerdp.freerdpcore.services.ManualBookmarkGateway;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class BackupViewModel extends AndroidViewModel
{
	private static final String TAG = "BackupViewModel";

	/** Backups are a few KB per bookmark; anything larger is not a backup. */
	private static final int MAX_BACKUP_SIZE = 16 * 1024 * 1024;

	/** Payload field holding the array of bookmark objects inside the decrypted JSON. */
	private static final String PAYLOAD_FIELD_BOOKMARKS = "bookmarks";
	private static final String PAYLOAD_FIELD_DB_VERSION = "databaseVersion";

	// Fields of a single bookmark object inside the payload JSON.
	private static final String FIELD_LABEL = "label";
	private static final String FIELD_USERNAME = "username";
	private static final String FIELD_PASSWORD = "password";
	private static final String FIELD_DOMAIN = "domain";
	private static final String FIELD_HOSTNAME = "hostname";
	private static final String FIELD_PORT = "port";
	private static final String FIELD_COLORS = "colors";
	private static final String FIELD_RESOLUTION = "resolution";
	private static final String FIELD_WIDTH = "width";
	private static final String FIELD_HEIGHT = "height";
	private static final String FIELD_SCALE_MODE = "scaleMode";
	private static final String FIELD_SCALE_DESKTOP = "scaleDesktop";
	private static final String FIELD_SCALE_DEVICE = "scaleDevice";
	private static final String FIELD_PERF_REMOTE_FX = "perfRemoteFx";
	private static final String FIELD_PERF_GFX = "perfGfx";
	private static final String FIELD_PERF_H264 = "perfGfxH264";
	private static final String FIELD_PERF_WALLPAPER = "perfWallpaper";
	private static final String FIELD_PERF_THEMING = "perfTheming";
	private static final String FIELD_PERF_FULL_WINDOW_DRAG = "perfFullWindowDrag";
	private static final String FIELD_PERF_MENU_ANIMATIONS = "perfMenuAnimations";
	private static final String FIELD_PERF_FONT_SMOOTHING = "perfFontSmoothing";
	private static final String FIELD_PERF_DESKTOP_COMPOSITION = "perfDesktopComposition";
	private static final String FIELD_LOAD_BALANCE_INFO = "loadBalanceInfo";
	private static final String FIELD_REDIRECT_SDCARD = "redirectSdcard";
	private static final String FIELD_REDIRECT_SOUND = "redirectSound";
	private static final String FIELD_REDIRECT_MICROPHONE = "redirectMicrophone";
	private static final String FIELD_REDIRECT_CAMERA = "redirectCamera";
	private static final String FIELD_REDIRECT_PRINTER = "redirectPrinter";
	private static final String FIELD_REDIRECT_CLIPBOARD = "redirectClipboard";
	private static final String FIELD_SECURITY = "security";
	private static final String FIELD_REMOTE_PROGRAM = "remoteProgram";
	private static final String FIELD_ALTERNATE_SHELL = "alternateShell";
	private static final String FIELD_WORK_DIR = "workDir";
	private static final String FIELD_CONSOLE_MODE = "consoleMode";
	private static final String FIELD_TLS_SEC_LEVEL = "tlsSecLevel";
	private static final String FIELD_TLS_MIN_LEVEL = "tlsMinLevel";
	private static final String FIELD_VM_CONNECT_MODE = "vmConnectMode";
	private static final String FIELD_VM_CONNECT_GUID = "vmConnectGuid";
	private static final String FIELD_ENABLE_GATEWAY = "enableGatewaySettings";
	private static final String FIELD_GATEWAY_HOSTNAME = "gatewayHostname";
	private static final String FIELD_GATEWAY_PORT = "gatewayPort";
	private static final String FIELD_GATEWAY_USERNAME = "gatewayUsername";
	private static final String FIELD_GATEWAY_PASSWORD = "gatewayPassword";
	private static final String FIELD_GATEWAY_DOMAIN = "gatewayDomain";
	private static final String FIELD_DEBUG_LEVEL = "debugLevel";
	private static final String FIELD_ASYNC_CHANNEL = "asyncChannel";
	private static final String FIELD_ASYNC_UPDATE = "asyncUpdate";

	/** Result of a finished export; count is the number of bookmarks written. */
	public static class ExportResult
	{
		public final int count;

		ExportResult(int count)
		{
			this.count = count;
		}
	}

	/** Result of a finished import; counts are newly added and skipped (duplicate) bookmarks. */
	public static class ImportResult
	{
		public final int added;
		public final int skipped;

		ImportResult(int added, int skipped)
		{
			this.added = added;
			this.skipped = skipped;
		}
	}

	/** Progress state shared by both operations; message is user presentable, never a secret. */
	public static class BackupState
	{
		public final boolean busy;
		public final boolean success;
		public final String message;

		BackupState(boolean busy, boolean success, String message)
		{
			this.busy = busy;
			this.success = success;
			this.message = message;
		}
	}

	private static final class NewerBackupException extends JSONException
	{
		NewerBackupException(long version)
		{
			super("Backup from a newer database version: " + version);
		}
	}

	private final MutableLiveData<BackupState> exportState = new MutableLiveData<>();
	private final MutableLiveData<BackupState> importState = new MutableLiveData<>();
	private final MutableLiveData<ExportResult> exportResult = new MutableLiveData<>();
	private final MutableLiveData<ImportResult> importResult = new MutableLiveData<>();
	private final MutableLiveData<Uri> checkedFile = new MutableLiveData<>();

	private final ManualBookmarkGateway bookmarkGateway;

	// Single-thread executor keeps crypto and DB work off the UI thread
	private final ExecutorService executor = Executors.newSingleThreadExecutor();

	public BackupViewModel(@NonNull Application application)
	{
		super(application);
		bookmarkGateway =
		    new ManualBookmarkGateway(AppDatabase.getInstance(application).bookmarkDao());
	}

	public LiveData<BackupState> getExportState()
	{
		return exportState;
	}

	public LiveData<BackupState> getImportState()
	{
		return importState;
	}

	public LiveData<ExportResult> getExportResult()
	{
		return exportResult;
	}

	public LiveData<ImportResult> getImportResult()
	{
		return importResult;
	}

	/** A file that passed {@link #checkBackupFile(Uri)}, null once consumed. */
	public LiveData<Uri> getCheckedFile()
	{
		return checkedFile;
	}

	public void consumeCheckedFile()
	{
		checkedFile.setValue(null);
	}

	/** Drops finished states and results, so they are not shown again after a recreation. */
	public void clearFinished()
	{
		clearIfDone(exportState);
		clearIfDone(importState);
		exportResult.setValue(null);
		importResult.setValue(null);
	}

	private static void clearIfDone(MutableLiveData<BackupState> state)
	{
		final BackupState value = state.getValue();
		if ((value != null) && !value.busy)
			state.setValue(null);
	}

	/** Checks that {@code uri} is a backup file before the password is asked. */
	public void checkBackupFile(Uri uri)
	{
		executor.execute(() -> {
			try
			{
				BackupCrypto.checkEnvelope(readFile(uri));
				checkedFile.postValue(uri);
			}
			catch (BackupCrypto.BackupCryptoException | IOException e)
			{
				Log.e(TAG, "Backup file check failed", e);
				importState.postValue(new BackupState(false, false, importError(e)));
			}
		});
	}

	/**
	 * Encrypts all bookmarks with the given password and writes the envelope to {@code uri}.
	 *
	 * @param password user password, at least {@link BackupCrypto#MIN_PASSWORD_LENGTH} chars
	 * @param uri      destination document uri picked via CreateDocument
	 */
	public void exportBookmarks(char[] password, Uri uri)
	{
		executor.execute(() -> {
			try
			{
				exportState.postValue(new BackupState(true, false, null));

				ArrayList<BookmarkBase> bookmarks = bookmarkGateway.findAll();
				String json = serializeBookmarks(bookmarks);

				// Encrypt fully in memory; no plaintext temp file is ever created.
				byte[] envelope = BackupCrypto.encrypt(
				    json.getBytes(java.nio.charset.StandardCharsets.UTF_8), password);

				try (java.io.OutputStream out =
				         getApplication().getContentResolver().openOutputStream(uri))
				{
					if (out == null)
						throw new IOException("Cannot open export destination");
					out.write(envelope);
				}

				exportResult.postValue(new ExportResult(bookmarks.size()));
				exportState.postValue(new BackupState(false, true, null));
			}
			catch (BackupCrypto.BackupCryptoException | IOException | JSONException e)
			{
				Log.e(TAG, "Export failed", e);
				String detail = e.getMessage() != null ? e.getMessage() : e.toString();
				String message = getApplication().getString(R.string.error_backup_failed, detail);
				exportState.postValue(new BackupState(false, false, message));
			}
		});
	}

	/** Deletes the file the export picker created, as long as nothing was written to it. */
	public void discardExportFile(Uri uri)
	{
		executor.execute(() -> {
			try (Cursor cursor = getApplication().getContentResolver().query(
			         uri, new String[] { OpenableColumns.SIZE }, null, null, null))
			{
				if (cursor == null || !cursor.moveToFirst() || cursor.isNull(0) ||
				    cursor.getLong(0) != 0)
					return;
				DocumentsContract.deleteDocument(getApplication().getContentResolver(), uri);
			}
			catch (FileNotFoundException | RuntimeException e)
			{
				Log.w(TAG, "Failed to delete " + uri, e);
			}
		});
	}

	/**
	 * Reads and decrypt the backup envelope from {@code uri}, validates the payload fully and
	 * merges it into the database.
	 *
	 * Duplicate policy: a bookmark is a duplicate when label, hostname, port and username all
	 * match an existing one (hostname compared case-insensitively); duplicates are SKIPPED, the
	 * existing entry is left untouched.
	 *
	 * @param password user password, at least {@link BackupCrypto#MIN_PASSWORD_LENGTH} chars
	 * @param uri      source document uri picked via OpenDocument
	 */
	public void importBookmarks(char[] password, Uri uri)
	{
		executor.execute(() -> {
			try
			{
				importState.postValue(new BackupState(true, false, null));

				byte[] envelope = readFile(uri);

				// Decrypt in memory; the plaintext never touches the filesystem.
				byte[] payload = BackupCrypto.decrypt(envelope, password);
				ArrayList<BookmarkEntity> incoming =
				    parseBookmarks(new String(payload, java.nio.charset.StandardCharsets.UTF_8));

				// Snapshot the existing bookmarks before touching the database.
				Set<String> existing = new HashSet<>();
				for (BookmarkBase bm : bookmarkGateway.findAll())
				{
					BookmarkEntity e = BookmarkConverter.toEntity(bm);
					existing.add(dedupeKey(e));
				}

				ArrayList<BookmarkBase> toImport = new ArrayList<>();
				int skipped = 0;
				for (BookmarkEntity e : incoming)
				{
					if (existing.contains(dedupeKey(e)))
					{
						skipped++;
						continue;
					}
					existing.add(dedupeKey(e));
					toImport.add(BookmarkConverter.toBookmark(e));
				}

				bookmarkGateway.insertAll(toImport);

				importResult.postValue(new ImportResult(toImport.size(), skipped));
				importState.postValue(new BackupState(false, true, null));
			}
			catch (BackupCrypto.BackupCryptoException | IOException | JSONException e)
			{
				Log.e(TAG, "Import failed", e);
				importState.postValue(new BackupState(false, false, importError(e)));
			}
		});
	}

	private byte[] readFile(Uri uri) throws IOException, BackupCrypto.BackupCryptoException
	{
		try (java.io.InputStream in = getApplication().getContentResolver().openInputStream(uri))
		{
			if (in == null)
				throw new IOException("Cannot open backup file");
			java.io.ByteArrayOutputStream buffer = new java.io.ByteArrayOutputStream();
			byte[] chunk = new byte[8192];
			int read;
			while ((read = in.read(chunk)) != -1)
			{
				if (buffer.size() + read > MAX_BACKUP_SIZE)
					throw new BackupCrypto.BackupCryptoException("Backup file too large");
				buffer.write(chunk, 0, read);
			}
			return buffer.toByteArray();
		}
		catch (SecurityException | IllegalArgumentException e)
		{
			throw new IOException("Cannot open backup file", e);
		}
	}

	private String importError(Exception e)
	{
		int id = R.string.error_backup_invalid_format;
		if (e instanceof BackupCrypto.WrongPasswordException)
			id = R.string.error_backup_wrong_password;
		else if (e instanceof NewerBackupException)
			id = R.string.error_backup_newer_version;
		else if (e instanceof BackupCrypto.NewerVersionException)
			id = R.string.error_backup_newer_version;
		else if (e instanceof IOException)
			id = R.string.error_backup_read_failed;
		return getApplication().getString(id);
	}

	@Override protected void onCleared()
	{
		super.onCleared();
		executor.shutdown(); // Clean up threads when ViewModel dies
	}

	/**
	 * Serializes bookmarks into the plaintext payload JSON: {@code
	 * {"databaseVersion":...,"bookmarks":[...]}}. Every persisted column is written so an export is
	 * a complete backup of the manual bookmarks.
	 */
	private static String serializeBookmarks(java.util.List<BookmarkBase> bookmarks)
	    throws JSONException
	{
		JSONArray array = new JSONArray();
		for (BookmarkBase bm : bookmarks)
		{
			BookmarkEntity e = BookmarkConverter.toEntity(bm);
			JSONObject o = new JSONObject();
			o.put(FIELD_LABEL, nullToEmpty(e.label));
			o.put(FIELD_USERNAME, nullToEmpty(e.username));
			o.put(FIELD_PASSWORD, nullToEmpty(e.password));
			o.put(FIELD_DOMAIN, nullToEmpty(e.domain));
			o.put(FIELD_HOSTNAME, nullToEmpty(e.hostname));
			o.put(FIELD_PORT, e.port);
			o.put(FIELD_COLORS, e.colors);
			o.put(FIELD_RESOLUTION, e.resolution);
			o.put(FIELD_WIDTH, e.width);
			o.put(FIELD_HEIGHT, e.height);
			o.put(FIELD_SCALE_MODE, e.scaleMode);
			o.put(FIELD_SCALE_DESKTOP, e.scaleDesktop);
			o.put(FIELD_SCALE_DEVICE, e.scaleDevice);
			o.put(FIELD_PERF_REMOTE_FX, e.perfRemoteFx);
			o.put(FIELD_PERF_GFX, e.perfGfx);
			o.put(FIELD_PERF_H264, e.perfGfxH264);
			o.put(FIELD_PERF_WALLPAPER, e.perfWallpaper);
			o.put(FIELD_PERF_THEMING, e.perfTheming);
			o.put(FIELD_PERF_FULL_WINDOW_DRAG, e.perfFullWindowDrag);
			o.put(FIELD_PERF_MENU_ANIMATIONS, e.perfMenuAnimations);
			o.put(FIELD_PERF_FONT_SMOOTHING, e.perfFontSmoothing);
			o.put(FIELD_PERF_DESKTOP_COMPOSITION, e.perfDesktopComposition);
			o.put(FIELD_LOAD_BALANCE_INFO, nullToEmpty(e.loadbalanceinfo));
			o.put(FIELD_REDIRECT_SDCARD, e.redirectSdcard);
			o.put(FIELD_REDIRECT_SOUND, e.redirectSound);
			o.put(FIELD_REDIRECT_MICROPHONE, e.redirectMicrophone);
			o.put(FIELD_REDIRECT_CAMERA, e.redirectCamera);
			o.put(FIELD_REDIRECT_PRINTER, e.redirectPrinter);
			o.put(FIELD_REDIRECT_CLIPBOARD, e.redirectClipboard);
			o.put(FIELD_SECURITY, e.security);
			o.put(FIELD_REMOTE_PROGRAM, e.remoteProgram);
			o.put(FIELD_ALTERNATE_SHELL, nullToEmpty(e.alternateShell));
			o.put(FIELD_WORK_DIR, nullToEmpty(e.workDir));
			o.put(FIELD_CONSOLE_MODE, e.consoleMode);
			o.put(FIELD_TLS_SEC_LEVEL, e.tlsSecLevel);
			o.put(FIELD_TLS_MIN_LEVEL, e.tlsMinLevel);
			o.put(FIELD_VM_CONNECT_MODE, e.vmConnectMode);
			o.put(FIELD_VM_CONNECT_GUID, e.vmConnectGuid);
			o.put(FIELD_ENABLE_GATEWAY, e.enableGatewaySettings);
			o.put(FIELD_GATEWAY_HOSTNAME, nullToEmpty(e.gatewayHostname));
			o.put(FIELD_GATEWAY_PORT, e.gatewayPort);
			o.put(FIELD_GATEWAY_USERNAME, nullToEmpty(e.gatewayUsername));
			o.put(FIELD_GATEWAY_PASSWORD, nullToEmpty(e.gatewayPassword));
			o.put(FIELD_GATEWAY_DOMAIN, nullToEmpty(e.gatewayDomain));
			o.put(FIELD_DEBUG_LEVEL, nullToEmpty(e.debugLevel));
			o.put(FIELD_ASYNC_CHANNEL, e.asyncChannel);
			o.put(FIELD_ASYNC_UPDATE, e.asyncUpdate);
			array.put(o);
		}

		JSONObject payload = new JSONObject();
		payload.put(PAYLOAD_FIELD_DB_VERSION, AppDatabase.DB_VERSION);
		payload.put(PAYLOAD_FIELD_BOOKMARKS, array);
		return payload.toString();
	}

	/**
	 * Parses the plaintext payload JSON. Every field is validated and converted to a complete
	 * {@link BookmarkEntity} before any database access happens.
	 */
	private static ArrayList<BookmarkEntity> parseBookmarks(String json) throws JSONException
	{
		JSONObject payload = new JSONObject(json);
		if (!payload.has(PAYLOAD_FIELD_DB_VERSION))
			throw new JSONException("Missing database version in backup payload");

		Object version = payload.get(PAYLOAD_FIELD_DB_VERSION);
		if (!(version instanceof Integer) && !(version instanceof Long))
			throw new JSONException("Invalid database version in backup payload");

		long backupVersion = ((Number)version).longValue();
		if (backupVersion <= 0 || backupVersion > Integer.MAX_VALUE)
			throw new JSONException("Invalid database version in backup payload");
		// Older backups only miss newer columns, which keep their defaults.
		if (backupVersion > AppDatabase.DB_VERSION)
			throw new NewerBackupException(backupVersion);

		JSONArray array = payload.optJSONArray(PAYLOAD_FIELD_BOOKMARKS);
		if (array == null)
			throw new JSONException("Backup payload has no bookmarks array");

		ArrayList<BookmarkEntity> result = new ArrayList<>(array.length());
		for (int i = 0; i < array.length(); i++)
		{
			JSONObject o = array.getJSONObject(i);
			BookmarkEntity e = new BookmarkEntity();
			e.label = requiredText(o, FIELD_LABEL);
			e.username = optionalText(o, FIELD_USERNAME);
			e.password = optionalText(o, FIELD_PASSWORD);
			e.domain = optionalText(o, FIELD_DOMAIN);
			e.hostname = requiredText(o, FIELD_HOSTNAME);
			e.port = o.optInt(FIELD_PORT, e.port);
			if (e.port < 1 || e.port > 65535)
				throw new JSONException("Invalid port at bookmark " + i);

			e.colors = o.optInt(FIELD_COLORS, e.colors);
			e.resolution = o.optInt(FIELD_RESOLUTION, e.resolution);
			e.width = o.optInt(FIELD_WIDTH, e.width);
			e.height = o.optInt(FIELD_HEIGHT, e.height);
			e.scaleMode = o.optString(FIELD_SCALE_MODE, e.scaleMode);
			e.scaleDesktop = (int)Math.round(o.optDouble(FIELD_SCALE_DESKTOP, e.scaleDesktop));
			e.scaleDevice = (int)Math.round(o.optDouble(FIELD_SCALE_DEVICE, e.scaleDevice));

			e.perfRemoteFx = o.optBoolean(FIELD_PERF_REMOTE_FX, e.perfRemoteFx);
			e.perfGfx = o.optBoolean(FIELD_PERF_GFX, e.perfGfx);
			e.perfGfxH264 = o.optBoolean(FIELD_PERF_H264, e.perfGfxH264);
			e.perfWallpaper = o.optBoolean(FIELD_PERF_WALLPAPER, e.perfWallpaper);
			e.perfTheming = o.optBoolean(FIELD_PERF_THEMING, e.perfTheming);
			e.perfFullWindowDrag = o.optBoolean(FIELD_PERF_FULL_WINDOW_DRAG, e.perfFullWindowDrag);
			e.perfMenuAnimations = o.optBoolean(FIELD_PERF_MENU_ANIMATIONS, e.perfMenuAnimations);
			e.perfFontSmoothing = o.optBoolean(FIELD_PERF_FONT_SMOOTHING, e.perfFontSmoothing);
			e.perfDesktopComposition =
			    o.optBoolean(FIELD_PERF_DESKTOP_COMPOSITION, e.perfDesktopComposition);

			e.loadbalanceinfo = optionalText(o, FIELD_LOAD_BALANCE_INFO);
			e.redirectSdcard = o.optBoolean(FIELD_REDIRECT_SDCARD, e.redirectSdcard);
			e.redirectSound = o.optInt(FIELD_REDIRECT_SOUND, e.redirectSound);
			e.redirectMicrophone = o.optBoolean(FIELD_REDIRECT_MICROPHONE, e.redirectMicrophone);
			e.redirectCamera = o.optBoolean(FIELD_REDIRECT_CAMERA, e.redirectCamera);
			e.redirectPrinter = o.optBoolean(FIELD_REDIRECT_PRINTER, e.redirectPrinter);
			e.redirectClipboard = o.optBoolean(FIELD_REDIRECT_CLIPBOARD, e.redirectClipboard);
			e.security = o.optInt(FIELD_SECURITY, e.security);
			e.remoteProgram = optionalText(o, FIELD_REMOTE_PROGRAM);
			e.alternateShell = optionalText(o, FIELD_ALTERNATE_SHELL);
			e.workDir = optionalText(o, FIELD_WORK_DIR);
			e.consoleMode = o.optBoolean(FIELD_CONSOLE_MODE, e.consoleMode);
			e.tlsSecLevel = o.optInt(FIELD_TLS_SEC_LEVEL, e.tlsSecLevel);
			e.tlsMinLevel = o.optInt(FIELD_TLS_MIN_LEVEL, e.tlsMinLevel);
			e.vmConnectMode = o.optBoolean(FIELD_VM_CONNECT_MODE, e.vmConnectMode);
			e.vmConnectGuid = o.optString(FIELD_VM_CONNECT_GUID, e.vmConnectGuid);

			e.enableGatewaySettings = o.optBoolean(FIELD_ENABLE_GATEWAY, e.enableGatewaySettings);
			e.gatewayHostname = o.optString(FIELD_GATEWAY_HOSTNAME, e.gatewayHostname);
			e.gatewayPort = o.optInt(FIELD_GATEWAY_PORT, e.gatewayPort);
			e.gatewayUsername = o.optString(FIELD_GATEWAY_USERNAME, e.gatewayUsername);
			e.gatewayPassword = o.optString(FIELD_GATEWAY_PASSWORD, e.gatewayPassword);
			e.gatewayDomain = o.optString(FIELD_GATEWAY_DOMAIN, e.gatewayDomain);

			e.debugLevel = o.optString(FIELD_DEBUG_LEVEL, e.debugLevel);
			e.asyncChannel = o.optBoolean(FIELD_ASYNC_CHANNEL, e.asyncChannel);
			e.asyncUpdate = o.optBoolean(FIELD_ASYNC_UPDATE, e.asyncUpdate);

			result.add(e);
		}
		return result;
	}

	// Case-insensitive hostname; label/port/username compared as-is.
	private static String dedupeKey(BookmarkEntity e)
	{
		return nullToEmpty(e.label) + "|" + nullToEmpty(e.hostname).toLowerCase(Locale.ROOT) + "|" +
		    e.port + "|" + nullToEmpty(e.username);
	}

	private static String requiredText(JSONObject o, String field) throws JSONException
	{
		String value = o.optString(field, "").trim();
		if (value.isEmpty())
			throw new JSONException("Missing field in backup payload: " + field);
		return value;
	}

	private static String optionalText(JSONObject o, String field)
	{
		return o.optString(field, "");
	}

	private static String nullToEmpty(String value)
	{
		return value == null ? "" : value;
	}
}
