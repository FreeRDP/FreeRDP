/*
   Bookmark editing activity

   Copyright 2013 Thincast Technologies GmbH, Author: Martin Fleisz

   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.presentation;

import android.os.Bundle;
import android.text.InputType;
import android.view.Menu;
import android.view.MenuInflater;
import android.view.MenuItem;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.lifecycle.ViewModelProvider;
import androidx.preference.EditTextPreference;
import androidx.preference.Preference;
import androidx.preference.PreferenceFragmentCompat;
import androidx.preference.PreferenceScreen;

import com.freerdp.freerdpcore.R;
import com.freerdp.freerdpcore.domain.BookmarkBase;
import com.freerdp.freerdpcore.domain.BookmarkEditStore;
import com.freerdp.freerdpcore.services.LibFreeRDP;

public class BookmarkActivity
    extends AppCompatActivity implements PreferenceFragmentCompat.OnPreferenceStartFragmentCallback
{
	public static final String PARAM_CONNECTION_REFERENCE = "conRef";

	private BookmarkViewModel viewModel;

	@Override protected void onCreate(Bundle savedInstanceState)
	{
		// Do not restore fragments/dialogs from saved instance state: AndroidX
		// EditTextPreference dialogs can contain the old password in their Bundles.
		// The ViewModel preserves the draft across configuration changes instead.
		super.onCreate(null);
		setContentView(R.layout.activity_bookmark);

		if (getSupportActionBar() != null)
		{
			getSupportActionBar().setDisplayHomeAsUpEnabled(true);
		}

		viewModel = new ViewModelProvider(this).get(BookmarkViewModel.class);

		viewModel.getSaveCompleteEvent().observe(this, isComplete -> {
			if (isComplete)
				finish();
		});

		viewModel.getImportFailedEvent().observe(this, failed -> {
			if (failed)
			{
				Toast.makeText(this, R.string.import_failed, Toast.LENGTH_SHORT).show();
				finish();
			}
		});

		viewModel.getBookmarkLiveData().observe(this, bookmark -> {
			// Attach the fragment only after the in-memory draft has been populated.
			if (getSupportFragmentManager().findFragmentByTag("main") == null)
			{
				getSupportFragmentManager()
				    .beginTransaction()
				    .replace(R.id.bookmark_fragment_container, new MainFragment(), "main")
				    .commit();
			}
		});

		viewModel.loadBookmark(getIntent().getExtras());

		getOnBackPressedDispatcher().addCallback(this, new OnBackPressedCallback(true) {
			@Override public void handleOnBackPressed()
			{
				if (getSupportFragmentManager().getBackStackEntryCount() > 0)
					getSupportFragmentManager().popBackStack();
				else
					handleRootBackPress();
			}
		});
	}

	@Override protected void onSaveInstanceState(Bundle outState)
	{
		super.onSaveInstanceState(outState);
		// A draft is intentionally RAM-only; do not hand preference dialog or
		// view hierarchy state (which can include passwords) to Android.
		outState.clear();
	}

	@Override protected void onRestoreInstanceState(Bundle savedInstanceState)
	{
		super.onRestoreInstanceState(new Bundle());
	}

	@Override public boolean onSupportNavigateUp()
	{
		getOnBackPressedDispatcher().onBackPressed();
		return true;
	}

	@Override public boolean onCreateOptionsMenu(Menu menu)
	{
		MenuInflater inflater = getMenuInflater();
		inflater.inflate(R.menu.bookmark_menu, menu);
		return true;
	}

	@Override public boolean onOptionsItemSelected(MenuItem item)
	{
		if (item.getItemId() == R.id.action_save)
		{
			BookmarkEditStore prefs = viewModel.getEditStore();
			if (!verifySettings(prefs))
			{
				new AlertDialog.Builder(this)
				    .setTitle(R.string.error_bookmark_incomplete_title)
				    .setMessage(R.string.error_bookmark_incomplete)
				    .setPositiveButton(R.string.cancel, (d, w) -> finish())
				    .setNegativeButton(R.string.cont, (d, w) -> d.cancel())
				    .show();
			}
			else
			{
				viewModel.saveBookmark();
			}
			return true;
		}
		return super.onOptionsItemSelected(item);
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
		    .replace(R.id.bookmark_fragment_container, fragment)
		    .addToBackStack(null)
		    .commit();
		return true;
	}

	private void handleRootBackPress()
	{
		BookmarkEditStore prefs = viewModel.getEditStore();
		if (!verifySettings(prefs))
		{
			new AlertDialog.Builder(this)
			    .setTitle(R.string.error_bookmark_incomplete_title)
			    .setMessage(R.string.error_bookmark_incomplete)
			    .setPositiveButton(R.string.cancel, (d, w) -> finish())
			    .setNegativeButton(R.string.cont, (d, w) -> d.cancel())
			    .show();
		}
		else if (viewModel.isNewBookmark() || viewModel.isSettingsChanged())
		{
			new AlertDialog.Builder(this)
			    .setTitle(R.string.dlg_title_save_bookmark)
			    .setMessage(R.string.dlg_save_bookmark)
			    .setPositiveButton(R.string.yes, (d, w) -> { viewModel.saveBookmark(); })
			    .setNegativeButton(R.string.no, (d, w) -> finish())
			    .show();
		}
		else
		{
			finish();
		}
	}

	private boolean verifySettings(BookmarkEditStore prefs)
	{
		return !prefs.getString("bookmark.label", "").isEmpty() &&
		    !prefs.getString("bookmark.hostname", "").isEmpty() &&
		    prefs.getInt("bookmark.port", -1) > 0;
	}

	/** All bookmark fragments share the same per-editor RAM store. */
	public abstract static class EditorFragment extends PreferenceFragmentCompat
	{
		protected BookmarkEditStore getEditStore()
		{
			return ((BookmarkActivity)requireActivity()).viewModel.getEditStore();
		}

		protected void loadPreferences(int resource, String rootKey)
		{
			// Set the data store before inflating any preferences, not afterwards.
			getPreferenceManager().setPreferenceDataStore(getEditStore());
			setPreferencesFromResource(resource, rootKey);
		}

		protected void configurePasswordPreference(String key)
		{
			EditTextPreference password = findPreference(key);
			if (password != null)
			{
				password.setOnBindEditTextListener(editText -> {
					editText.setInputType(InputType.TYPE_CLASS_TEXT |
					                      InputType.TYPE_TEXT_VARIATION_PASSWORD);
					editText.setSingleLine(true);
					editText.setSaveEnabled(false);
					editText.setFreezesText(false);
					editText.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);
					editText.setImeOptions(editText.getImeOptions() |
					                       EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING);
				});
			}
		}
	}

	/** Root screen loaded by the activity on start-up. */

	// -------------------------------------------------------------------------

	public static class MainFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.bookmark_settings, rootKey);

			Preference credPref = findPreference("bookmark.credentials");
			if (credPref != null)
			{
				credPref.setSummaryProvider(preference -> {
					BookmarkEditStore sp = getEditStore();
					String username = sp.getString("bookmark.username", "<none>");
					String domain = sp.getString("bookmark.domain", "");

					if (username.isEmpty())
						return "<none>";

					if (!domain.isEmpty())
						return domain + "\\" + username;

					return username;
				});
			}

			Preference screenPref = findPreference("bookmark.screen");
			if (screenPref != null)
			{
				screenPref.setSummaryProvider(preference -> {
					BookmarkEditStore sp = getEditStore();
					String res = sp.getString("bookmark.resolution", "800x600");
					if ("automatic".equals(res))
						res = getString(R.string.resolution_automatic);
					else if ("custom".equals(res))
						res = getString(R.string.resolution_custom);
					else if ("fitscreen".equals(res))
						res = getString(R.string.resolution_fit);
					int colors = sp.getInt("bookmark.colors", 16);
					return res + "@" + colors;
				});
			}
		}
	}

	// -------------------------------------------------------------------------

	public static class CredentialsFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.credentials_settings, rootKey);
			configurePasswordPreference("bookmark.password");

			Preference passwordPref = findPreference("bookmark.password");
			if (passwordPref != null)
			{
				passwordPref.setSummaryProvider(preference -> {
					BookmarkEditStore sp = getEditStore();
					String pwd = sp.getString("bookmark.password", "");
					return pwd.isEmpty() ? getString(R.string.settings_password_empty)
					                     : getString(R.string.settings_password_present);
				});
			}
		}
	}

	// -------------------------------------------------------------------------

	public static class ScreenFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.screen_settings, rootKey);
			applyInitialScreenState();
			setIntSummaryProvider();
		}

		@Override public void onStart()
		{
			super.onStart();
			Preference res = findPreference("bookmark.resolution");
			if (res != null)
			{
				res.setOnPreferenceChangeListener((pref, newValue) -> {
					boolean custom = "custom".equalsIgnoreCase((String)newValue);
					setEnabled("bookmark.width", custom);
					setEnabled("bookmark.height", custom);
					return true;
				});
			}
			Preference scale = findPreference("bookmark.scale_mode");
			if (scale != null)
			{
				scale.setOnPreferenceChangeListener((pref, newValue) -> {
					boolean custom = "custom".equalsIgnoreCase((String)newValue);
					setEnabled("bookmark.scale_desktop", custom);
					setEnabled("bookmark.scale_device", custom);
					return true;
				});
			}
		}

		private void applyInitialScreenState()
		{
			BookmarkEditStore prefs = getEditStore();
			boolean custom = "custom".equalsIgnoreCase(prefs.getString("bookmark.resolution", ""));
			setEnabled("bookmark.width", custom);
			setEnabled("bookmark.height", custom);

			custom = "custom".equalsIgnoreCase(prefs.getString("bookmark.scale_mode", ""));
			setEnabled("bookmark.scale_desktop", custom);
			setEnabled("bookmark.scale_device", custom);
		}

		private void setEnabled(String key, boolean enabled)
		{
			Preference p = findPreference(key);
			if (p != null)
				p.setEnabled(enabled);
		}

		private void setIntSummaryProvider()
		{
			Preference resPref = findPreference("bookmark.resolution");
			if (resPref != null)
			{
				resPref.setSummaryProvider(preference -> {
					BookmarkEditStore sp = getEditStore();
					String res = sp.getString("bookmark.resolution", "800x600");
					if ("automatic".equals(res))
						return getString(R.string.resolution_automatic);
					if ("custom".equals(res))
						return getString(R.string.resolution_custom);
					if ("fitscreen".equals(res))
						return getString(R.string.resolution_fit);
					return res;
				});
			}

			Preference scaleDesktopPref = findPreference("bookmark.scale_desktop");
			if (scaleDesktopPref != null)
			{
				scaleDesktopPref.setSummaryProvider(preference -> {
					BookmarkEditStore sp = getEditStore();
					return sp.getInt("bookmark.scale_desktop", 100) + "%";
				});
			}
		}
	}

	// -------------------------------------------------------------------------

	public static class PerformanceFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.performance_flags, rootKey);
			if (!LibFreeRDP.hasH264Support())
			{
				Preference p = findPreference(getString(R.string.preference_key_h264));
				if (p != null)
					p.setEnabled(false);
			}
		}
	}

	// -------------------------------------------------------------------------

	public static class AdvancedFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.advanced_settings, rootKey);

			if (!LibFreeRDP.hasCameraRedirectionSupport())
				setEnabled("bookmark.redirect_camera", false);

			BookmarkEditStore prefs = getEditStore();

			// Apply initial enabled states based on saved checkbox values.
			setEnabled("bookmark.gateway_settings",
			           prefs.getBoolean("bookmark.enable_gateway_settings", false));
			setEnabled("bookmark.vmconnect_guid",
			           prefs.getBoolean("bookmark.vmconnect_mode", false));

			// Hide gateway section for non-manual bookmarks.
			BookmarkViewModel vm =
			    new ViewModelProvider(requireActivity()).get(BookmarkViewModel.class);
			BookmarkBase bookmark = vm.getBookmark();
			if (bookmark != null && bookmark.getType() != BookmarkBase.TYPE_MANUAL)
			{
				PreferenceScreen screen = getPreferenceScreen();
				removeIfPresent(screen, "bookmark.enable_gateway_settings");
				removeIfPresent(screen, "bookmark.gateway_settings");
			}
		}

		@Override public void onStart()
		{
			super.onStart();

			Preference gwCheck = findPreference("bookmark.enable_gateway_settings");
			if (gwCheck != null)
			{
				gwCheck.setOnPreferenceChangeListener((pref, newValue) -> {
					setEnabled("bookmark.gateway_settings", (Boolean)newValue);
					return true;
				});
			}

			Preference vmCheck = findPreference("bookmark.vmconnect_mode");
			if (vmCheck != null)
			{
				vmCheck.setOnPreferenceChangeListener((pref, newValue) -> {
					setEnabled("bookmark.vmconnect_guid", (Boolean)newValue);
					return true;
				});
			}
		}

		private void setEnabled(String key, boolean enabled)
		{
			Preference p = findPreference(key);
			if (p != null)
				p.setEnabled(enabled);
		}

		private void removeIfPresent(PreferenceScreen screen, String key)
		{
			Preference p = findPreference(key);
			if (p != null)
				screen.removePreference(p);
		}
	}

	// -------------------------------------------------------------------------

	public static class GatewayFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.gateway_settings, rootKey);
			configurePasswordPreference("bookmark.gateway_password");
		}
	}

	// -------------------------------------------------------------------------

	public static class DebugFragment extends EditorFragment
	{
		@Override public void onCreatePreferences(Bundle savedInstanceState, String rootKey)
		{
			loadPreferences(R.xml.debug_settings, rootKey);
		}
	}
}
