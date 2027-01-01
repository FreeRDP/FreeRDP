/*
   Application Settings Activity

   Copyright 2013 Thincast Technologies GmbH, Author: Martin Fleisz

   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.presentation;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Bundle;
import android.text.InputType;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Toast;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.app.AppCompatDelegate;
import androidx.lifecycle.ViewModelProvider;
import androidx.preference.ListPreference;
import androidx.preference.Preference;
import androidx.preference.PreferenceFragmentCompat;
import androidx.preference.PreferenceManager;

import com.freerdp.freerdpcore.R;
import com.freerdp.freerdpcore.security.BackupCrypto;

import java.io.File;
import java.util.Calendar;
import java.util.Locale;
import java.util.UUID;
import java.util.function.Consumer;

public class ApplicationSettingsActivity
    extends AppCompatActivity implements PreferenceFragmentCompat.OnPreferenceStartFragmentCallback
{
	@Override protected void onCreate(Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);
		setContentView(R.layout.activity_settings);

		// Ensure app setting defaults are initialised and the client name is set.
		get(this);

		if (getSupportActionBar() != null)
		{
			getSupportActionBar().setDisplayHomeAsUpEnabled(true);
		}

		if (savedInstanceState == null)
		{
			getSupportFragmentManager()
			    .beginTransaction()
			    .replace(R.id.settings_fragment_container, new MainFragment())
			    .commit();
		}
	}

	@Override public boolean onSupportNavigateUp()
	{
		if (getSupportFragmentManager().getBackStackEntryCount() > 0)
		{
			getSupportFragmentManager().popBackStack();
		}
		else
		{
			finish();
		}
		return true;
	}

	@Override
	public boolean onPreferenceStartFragment(PreferenceFragmentCompat caller, Preference pref)
	{
		PreferenceFragmentCompat fragment =
		    (PreferenceFragmentCompat)getSupportFragmentManager().getFragmentFactory().instantiate(
		        getClassLoader(), pref.getFragment());
		fragment.setArguments(pref.getExtras());

		getSupportFragmentManager()
		    .beginTransaction()
		    .replace(R.id.settings_fragment_container, fragment)
		    .addToBackStack(null)
		    .commit();
		return true;
	}

	// =========================================================================
	// Inner PreferenceFragmentCompat classes — one per settings category.
	// The app:fragment attribute in settings_app_headers.xml references these
	// using the $ notation, e.g. "...ApplicationSettingsActivity$ClientFragment".
	// =========================================================================

	/** Root screen listing all settings categories. */
	public static class MainFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_headers, rootKey);
		}
	}

	// -------------------------------------------------------------------------

	public static class ClientFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_client, rootKey);
		}
	}

	// -------------------------------------------------------------------------

	public static class UiFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_ui, rootKey);
			ListPreference theme = findPreference(getString(R.string.pref_key_theme));
			if (theme != null)
				theme.setOnPreferenceChangeListener((p, v) -> {
					AppCompatDelegate.setDefaultNightMode(nightModeFor((String)v));
					requireActivity().recreate();
					return true;
				});
		}
	}

	// -------------------------------------------------------------------------

	public static class PowerFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_power, rootKey);
		}
	}

	// -------------------------------------------------------------------------

	public static class BackupFragment extends PreferenceFragmentCompat
	{
		private BackupViewModel viewModel;
		private ActivityResultLauncher<String> exportLauncher;
		private ActivityResultLauncher<String[]> importLauncher;

		@Override public void onCreate(Bundle savedInstanceState)
		{
			super.onCreate(savedInstanceState);

			viewModel = new ViewModelProvider(this).get(BackupViewModel.class);

			// LiveData observers must be registered here and not in onCreatePreferences():
			// PreferenceFragmentCompat invokes onCreatePreferences() from within onCreate()
			// *before* the rest of this method body runs, so 'viewModel' would still be
			// null at that point (NPE on fragment creation).
			viewModel.getExportState().observe(this, this::onBackupStateChanged);
			viewModel.getImportState().observe(this, this::onBackupStateChanged);
			viewModel.getExportResult().observe(this, result -> {
				if (result == null)
					return;
				Toast
				    .makeText(requireContext(),
				              getString(R.string.info_export_success, result.count),
				              Toast.LENGTH_LONG)
				    .show();
				viewModel.clearFinished();
			});
			viewModel.getImportResult().observe(this, result -> {
				if (result == null)
					return;
				Toast
				    .makeText(requireContext(),
				              getString(R.string.info_import_success, result.added, result.skipped),
				              Toast.LENGTH_LONG)
				    .show();
				viewModel.clearFinished();
			});

			viewModel.getCheckedFile().observe(this, this::onBackupFileChecked);

			exportLauncher = registerForActivityResult(
			    new ActivityResultContracts.CreateDocument("application/octet-stream"),
			    this::onExportLocationPicked);
			importLauncher = registerForActivityResult(new ActivityResultContracts.OpenDocument(),
			                                           this::onImportLocationPicked);
		}

		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_backup, rootKey);

			Preference exportBookmarks =
			    findPreference(getString(R.string.preference_key_security_export_bookmarks));
			if (exportBookmarks != null)
				exportBookmarks.setOnPreferenceClickListener(pref -> {
					startExport();
					return true;
				});

			Preference importBookmarks =
			    findPreference(getString(R.string.preference_key_security_import_bookmarks));
			if (importBookmarks != null)
				importBookmarks.setOnPreferenceClickListener(pref -> {
					startImport();
					return true;
				});
		}

		private void onBackupStateChanged(BackupViewModel.BackupState state)
		{
			if (state == null)
				return;

			if (state.busy)
			{
				Toast.makeText(requireContext(), R.string.info_backup_busy, Toast.LENGTH_SHORT)
				    .show();
			}
			else if (!state.success && state.message != null)
			{
				new AlertDialog.Builder(requireContext())
				    .setTitle(R.string.settings_header_backup)
				    .setMessage(state.message)
				    .setPositiveButton(android.R.string.ok, null)
				    .show();
				viewModel.clearFinished();
			}
		}

		private static EditText newPasswordField(Context context)
		{
			EditText field = new EditText(context);
			field.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
			return field;
		}

		private static void setPasswordVisible(boolean visible, EditText... fields)
		{
			final int variation = visible ? InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
			                              : InputType.TYPE_TEXT_VARIATION_PASSWORD;
			for (EditText field : fields)
			{
				if (field == null)
					continue;
				field.setInputType(InputType.TYPE_CLASS_TEXT | variation);
				field.setSelection(field.length());
			}
		}

		private void showPasswordDialog(boolean confirm, Consumer<char[]> action, Runnable onCancel)
		{
			Context context = requireContext();
			final EditText passwordView = newPasswordField(context);
			final EditText confirmView = confirm ? newPasswordField(context) : null;
			LinearLayout layout = new LinearLayout(context);
			layout.setOrientation(LinearLayout.VERTICAL);
			layout.addView(passwordView);
			if (confirmView != null)
			{
				confirmView.setHint(R.string.dlg_hint_backup_password_confirm);
				layout.addView(confirmView);
			}
			CheckBox showPassword = new CheckBox(context);
			showPassword.setText(R.string.dlg_backup_show_password);
			showPassword.setOnCheckedChangeListener(
			    (button, checked) -> setPasswordVisible(checked, passwordView, confirmView));
			layout.addView(showPassword);

			AlertDialog dialog =
			    new AlertDialog.Builder(context)
			        .setTitle(R.string.dlg_title_backup_password)
			        .setMessage(getString(R.string.dlg_msg_backup_password,
			                              BackupCrypto.MIN_PASSWORD_LENGTH))
			        .setView(layout)
			        .setPositiveButton(android.R.string.ok, null) // handler set below, see onShow
			        .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
			        .create();
			if (onCancel != null)
				dialog.setOnCancelListener(d -> onCancel.run());

			// Intercept the positive button while the dialog is still shown: a too-short
			// password shows a hint and keeps the dialog open so the user can retry instead
			// of silently losing their input.
			dialog.setOnShowListener(d -> {
				Button ok = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
				if (ok == null)
					return;
				ok.setOnClickListener(v -> {
					String password = passwordView.getText().toString();
					if (password.length() < BackupCrypto.MIN_PASSWORD_LENGTH)
					{
						Toast
						    .makeText(context,
						              getString(R.string.error_backup_password_too_short,
						                        BackupCrypto.MIN_PASSWORD_LENGTH),
						              Toast.LENGTH_LONG)
						    .show();
						return; // keep dialog open for retry
					}
					if (confirmView != null && !password.equals(confirmView.getText().toString()))
					{
						Toast
						    .makeText(context, R.string.error_backup_password_mismatch,
						              Toast.LENGTH_LONG)
						    .show();
						return;
					}
					action.accept(password.toCharArray());
					d.dismiss();
				});
			});

			dialog.show();
		}

		private void startExport()
		{
			String fileName = String.format(Locale.US, "afreerdp-backup-%1$tY%1$tm%1$td.json",
			                                Calendar.getInstance().getTime());
			exportLauncher.launch(fileName);
		}

		private void onExportLocationPicked(Uri uri)
		{
			if (uri == null)
				return;
			final Runnable deleteFile = () -> viewModel.discardExportFile(uri);
			showPasswordDialog(true,
			                   password -> viewModel.exportBookmarks(password, uri), deleteFile);
		}

		private void startImport()
		{
			importLauncher.launch(new String[] { "*/*" });
		}

		private void onImportLocationPicked(Uri uri)
		{
			if (uri == null)
				return;
			viewModel.checkBackupFile(uri);
		}

		private void onBackupFileChecked(Uri uri)
		{
			if (uri == null)
				return;
			viewModel.consumeCheckedFile();
			showPasswordDialog(false, password -> viewModel.importBookmarks(password, uri), null);
		}
	}

	public static class SecurityFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_security, rootKey);

			Preference clearCache =
			    findPreference(getString(R.string.preference_key_security_clear_certificate_cache));
			if (clearCache != null)
				clearCache.setOnPreferenceClickListener(pref -> {
					showClearCacheDialog();
					return true;
				});
		}

		private void showClearCacheDialog()
		{
			new AlertDialog
			    .Builder(requireContext()) // TODO: DialogFragment with ViewModel to survive config
			                               // changes
			    .setTitle(R.string.dlg_title_clear_cert_cache)
			    .setMessage(R.string.dlg_msg_clear_cert_cache)
			    .setPositiveButton(android.R.string.ok,
			                       (d, w) -> {
				                       clearCertificateCache();
				                       d.dismiss();
			                       })
			    .setNegativeButton(android.R.string.cancel, (d, w) -> d.dismiss())
			    .setIcon(android.R.drawable.ic_delete)
			    .show();
		}

		private boolean deleteDirectory(File dir)
		{
			if (dir.isDirectory())
			{
				String[] children = dir.list();
				if (children == null) // deleted concurrently or not listable: treat as empty
					return dir.delete();
				for (String file : children)
				{
					if (!deleteDirectory(new File(dir, file)))
						return false;
				}
			}
			return dir.delete();
		}

		private void clearCertificateCache()
		{
			Context context = requireContext();
			File dir = new File(context.getFilesDir() + "/.freerdp");
			if (dir.exists())
			{
				if (deleteDirectory(dir))
					Toast.makeText(context, R.string.info_reset_success, Toast.LENGTH_LONG).show();
				else
					Toast.makeText(context, R.string.info_reset_failed, Toast.LENGTH_LONG).show();
			}
			else
			{
				Toast.makeText(context, R.string.info_reset_success, Toast.LENGTH_LONG).show();
			}
		}
	}

	public static class ExperimentalFragment extends PreferenceFragmentCompat
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			setPreferencesFromResource(R.xml.settings_app_experimental, rootKey);
		}
	}

	// Preference key convention: "experimental.<feature>".
	public static boolean isExperimentalEnabled(Context context, String feature)
	{
		return get(context).getBoolean("experimental." + feature, false);
	}

	public static SharedPreferences get(Context context)
	{
		Context appContext = context.getApplicationContext();
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_client, false);
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_power, false);
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_security, false);
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_ui, false);
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_backup, false);
		PreferenceManager.setDefaultValues(appContext, R.xml.settings_app_experimental, false);
		SharedPreferences preferences = PreferenceManager.getDefaultSharedPreferences(appContext);

		final String key = context.getString(R.string.preference_key_client_name);
		final String value = preferences.getString(key, "");
		if (value.isEmpty())
		{
			final String android_id = UUID.randomUUID().toString();
			final String defaultValue = context.getString(R.string.preference_default_client_name);
			final String name = defaultValue + "-" + android_id;
			preferences.edit().putString(key, name.substring(0, 31)).apply();
		}

		return preferences;
	}

	public static int getDisconnectTimeout(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getInt(
		    context.getString(R.string.preference_key_power_disconnect_timeout), 0);
	}

	public static boolean getKeepScreenOnWhenConnected(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_power_keep_screen_on_when_connected), false);
	}

	public static boolean getAutoReconnect(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_power_auto_reconnect), true);
	}

	public static boolean getHideStatusBar(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(context.getString(R.string.preference_key_ui_hide_status_bar),
		                              false);
	}

	public static boolean getHideNavigationBar(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_hide_navigation_bar), false);
	}

	public static boolean getFitRoundedCorners(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_fit_rounded_corners), false);
	}

	public static boolean getUseBackAsAltf4(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_use_back_as_altf4), false);
	}

	public static boolean getPhysicalKeyboardDeviceLayout(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_physical_keyboard_device_layout), false);
	}

	public static boolean getAcceptAllCertificates(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_accept_certificates), false);
	}

	public static boolean getSwapMouseButtons(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_swap_mouse_buttons), false);
	}

	public static boolean getInvertScrolling(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_invert_scrolling), true);
	}

	public static boolean getAskOnExit(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(context.getString(R.string.preference_key_ui_ask_on_exit),
		                              true);
	}

	public static boolean getAutoScrollTouchPointer(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getBoolean(
		    context.getString(R.string.preference_key_ui_auto_scroll_touchpointer), false);
	}

	// True if raw multi-touch contacts should be forwarded to the remote (MS-RDPEI)
	// instead of being translated into mouse gestures.
	public static boolean getNativeTouch(Context context)
	{
		return isExperimentalEnabled(context, "native_touch");
	}

	public static String getClientName(Context context)
	{
		SharedPreferences preferences = get(context);
		return preferences.getString(context.getString(R.string.preference_key_client_name), "");
	}

	public static int getNightMode(Context context)
	{
		return nightModeFor(
		    get(context).getString(context.getString(R.string.pref_key_theme), "auto"));
	}

	private static int nightModeFor(String value)
	{
		switch (value)
		{
			case "light":
				return AppCompatDelegate.MODE_NIGHT_NO;
			case "dark":
				return AppCompatDelegate.MODE_NIGHT_YES;
			default:
				return AppCompatDelegate.MODE_NIGHT_FOLLOW_SYSTEM;
		}
	}
}
