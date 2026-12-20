/*
   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.domain;

import org.junit.Test;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class BookmarkEditStoreTest
{
	@Test public void editorsAreIndependent()
	{
		BookmarkEditStore first = new BookmarkEditStore();
		BookmarkEditStore second = new BookmarkEditStore();
		first.putString("bookmark.password", "test-password");
		assertEquals("", second.getString("bookmark.password", ""));
	}

	@Test public void snapshotIsIndependent()
	{
		BookmarkEditStore draft = new BookmarkEditStore();
		draft.putString("bookmark.gateway_password", "test-gateway");
		BookmarkEditStore snapshot = draft.snapshot();
		draft.clear();
		assertEquals("test-gateway", snapshot.getString("bookmark.gateway_password", ""));
		snapshot.clear();
		assertEquals("", snapshot.getString("bookmark.gateway_password", ""));
	}

	@Test public void defaultsAndDirtyFlag()
	{
		BookmarkEditStore draft = new BookmarkEditStore();
		assertEquals(3389, draft.getInt("port", 3389));
		assertTrue(draft.getBoolean("enabled", true));
		draft.putInt("port", 3389);
		assertTrue(draft.isChanged());
		draft.markClean();
		draft.putInt("port", 3389);
		assertFalse(draft.isChanged());
		draft.clear();
		assertFalse(draft.isChanged());
	}

	@Test public void clearRemovesBothPasswords()
	{
		BookmarkEditStore draft = new BookmarkEditStore();
		draft.putString("bookmark.password", "rdp-test");
		draft.putString("bookmark.gateway_password", "gateway-test");
		draft.clear();
		assertEquals("", draft.getString("bookmark.password", ""));
		assertEquals("", draft.getString("bookmark.gateway_password", ""));
		assertFalse(draft.isChanged());
	}

	@Test public void draftChangesDoNotAlterOriginalBookmarkUntilSave()
	{
		BookmarkBase original = new BookmarkBase();
		original.setPassword("original");
		original.setPort(3389);
		BookmarkEditStore draft = new BookmarkEditStore();
		original.writeToEditStore(draft);
		draft.putString("bookmark.password", "edited");
		draft.putInt("bookmark.port", 3390);
		draft.putBoolean("bookmark.enable_gateway_settings", true);
		assertEquals("original", original.getPassword());
		assertEquals(3389, original.getPort());
		assertTrue(draft.isChanged());
		BookmarkBase saved = new BookmarkBase();
		saved.readFromEditStore(draft);
		assertEquals("edited", saved.getPassword());
		assertEquals(3390, saved.getPort());
		assertTrue(saved.getEnableGatewaySettings());
	}

	@Test public void bookmarkAndGatewayPasswordRoundTrip()
	{
		BookmarkBase source = new BookmarkBase();
		source.setPassword("rdp-test");
		source.getGatewaySettings().setPassword("gateway-test");
		BookmarkEditStore draft = new BookmarkEditStore();
		source.writeToEditStore(draft);
		assertFalse(draft.isChanged());
		BookmarkBase restored = new BookmarkBase();
		restored.readFromEditStore(draft);
		assertEquals("rdp-test", restored.getPassword());
		assertEquals("gateway-test", restored.getGatewaySettings().getPassword());
	}
}
