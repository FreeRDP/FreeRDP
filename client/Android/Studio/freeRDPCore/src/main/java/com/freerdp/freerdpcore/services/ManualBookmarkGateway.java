/*
   Manual bookmarks database gateway

   Copyright 2013 Thincast Technologies GmbH, Author: Martin Fleisz

   This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
   If a copy of the MPL was not distributed with this file, You can obtain one at
   http://mozilla.org/MPL/2.0/.
*/

package com.freerdp.freerdpcore.services;

import androidx.lifecycle.LiveData;

import com.freerdp.freerdpcore.data.BookmarkConverter;
import com.freerdp.freerdpcore.data.BookmarkDao;
import com.freerdp.freerdpcore.data.BookmarkEntity;
import com.freerdp.freerdpcore.domain.BookmarkBase;

import java.util.ArrayList;
import java.util.List;

public class ManualBookmarkGateway
{
	private final BookmarkDao dao;

	public ManualBookmarkGateway(BookmarkDao dao)
	{
		this.dao = dao;
	}

	public LiveData<List<BookmarkEntity>> getAllLiveData()
	{
		return dao.getAllLiveData();
	}

	public ArrayList<BookmarkBase> findAll()
	{
		List<BookmarkEntity> entities = dao.getAll();
		ArrayList<BookmarkBase> result = new ArrayList<>(entities.size());
		for (BookmarkEntity e : entities)
			result.add(BookmarkConverter.toBookmark(e));
		return result;
	}

	public BookmarkBase findById(long id)
	{
		BookmarkEntity e = dao.getById(id);
		return (e != null) ? BookmarkConverter.toBookmark(e) : null;
	}

	public long insert(BookmarkBase bookmark)
	{
		long newId = dao.insert(BookmarkConverter.toEntity(bookmark));
		bookmark.setId(newId);
		return newId;
	}

	public boolean update(BookmarkBase bookmark)
	{
		dao.update(BookmarkConverter.toEntity(bookmark));
		return true;
	}

	public boolean delete(long id)
	{
		dao.deleteById(id);
		return true;
	}

	/**
	 * Atomically replaces every stored bookmark with the given ones (used by backup import
	 * in replace mode). Ids of the passed bookmarks are updated with their new row ids.
	 */
	public void replaceAll(List<BookmarkBase> bookmarks)
	{
		List<BookmarkEntity> entities = new ArrayList<>(bookmarks.size());
		for (BookmarkBase bookmark : bookmarks)
			entities.add(BookmarkConverter.toEntity(bookmark));
		dao.replaceAll(entities);
		for (int i = 0; i < bookmarks.size(); i++)
			bookmarks.get(i).setId(entities.get(i).id);
	}

	/**
	 * Atomically inserts the given bookmarks while keeping every existing row (used by
	 * backup import in merge mode). Ids of the passed bookmarks are updated with their
	 * new row ids.
	 */
	public void insertAll(List<BookmarkBase> bookmarks)
	{
		List<BookmarkEntity> entities = new ArrayList<>(bookmarks.size());
		for (BookmarkBase bookmark : bookmarks)
			entities.add(BookmarkConverter.toEntity(bookmark));
		dao.insertAll(entities);
		for (int i = 0; i < bookmarks.size(); i++)
			bookmarks.get(i).setId(entities.get(i).id);
	}

	public ArrayList<BookmarkBase> findByLabelOrHostnameLike(String pattern)
	{
		List<BookmarkEntity> entities = dao.search("%" + pattern + "%");
		ArrayList<BookmarkBase> result = new ArrayList<>(entities.size());
		for (BookmarkEntity e : entities)
			result.add(BookmarkConverter.toBookmark(e));
		return result;
	}
}
