/*
   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.domain;

import androidx.preference.PreferenceDataStore;

import java.util.HashMap;
import java.util.Map;
import java.util.Objects;

/**
 * Session-only storage for the bookmark editor. No Context, SharedPreferences, file,
 * or saved-state handle is used. Each BookmarkViewModel owns its own instance.
 */
public final class BookmarkEditStore extends PreferenceDataStore
{
	private final Map<String, Object> values = new HashMap<>();
	private boolean changed;

	private synchronized void put(String key, Object value)
	{
		Object old = value == null ? values.remove(key) : values.put(key, value);
		if (!Objects.equals(old, value))
			changed = true;
	}

	private synchronized <T> T get(String key, T defaultValue, Class<T> type)
	{
		Object value = values.get(key);
		return value == null ? defaultValue : type.cast(value);
	}

	@Override public void putString(String key, String value)
	{
		put(key, value);
	}

	@Override public String getString(String key, String defaultValue)
	{
		return get(key, defaultValue, String.class);
	}

	@Override public void putInt(String key, int value)
	{
		put(key, value);
	}

	@Override public int getInt(String key, int defaultValue)
	{
		return get(key, defaultValue, Integer.class);
	}

	@Override public void putBoolean(String key, boolean value)
	{
		put(key, value);
	}

	@Override public boolean getBoolean(String key, boolean defaultValue)
	{
		return get(key, defaultValue, Boolean.class);
	}

	public synchronized boolean isChanged()
	{
		return changed;
	}

	public synchronized void markClean()
	{
		changed = false;
	}

	public synchronized void clear()
	{
		values.clear();
		changed = false;
	}

	/** Independent snapshot so an asynchronous save cannot see a partially edited draft. */
	public synchronized BookmarkEditStore snapshot()
	{
		BookmarkEditStore copy = new BookmarkEditStore();
		copy.values.putAll(values);
		copy.changed = changed;
		return copy;
	}
}
