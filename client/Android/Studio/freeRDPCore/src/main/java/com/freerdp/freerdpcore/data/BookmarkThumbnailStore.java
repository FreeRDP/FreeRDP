/*
    FreeRDP: A Remote Desktop Protocol Implementation

    Copyright 2026

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

package com.freerdp.freerdpcore.data;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.util.AtomicFile;
import android.util.Log;

import androidx.lifecycle.MutableLiveData;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Persists session thumbnails per bookmark id as PNG files.
 *
 * A single background executor performs all disk I/O; observers can watch
 * {@link #revision()} to be notified whenever the set of stored thumbnails
 * changes.
 */
public final class BookmarkThumbnailStore
{
	private static final String TAG = "BookmarkThumbnailStore";

	private static final String DIRECTORY_NAME = "session_thumbnails";

	/** Thumbnails are scaled down to at most this width, never upscaled. */
	static final int MAX_THUMBNAIL_WIDTH_PX = 320;

	/** PNG has no quality notion as such; kept for the compress call. */
	private static final int PNG_QUALITY = 100;

	private static final ExecutorService EXECUTOR = Executors.newSingleThreadExecutor();

	private static final MutableLiveData<Integer> REVISION = new MutableLiveData<>(0);

	private BookmarkThumbnailStore()
	{
	}

	/**
	 * Asynchronously persists the given bitmap as the thumbnail
	 * of the given bookmark.
	 *
	 * Ownership of the bitmap is transferred to this method.
	 * The caller must not modify, reuse or recycle the bitmap
	 * after calling this method.
	 */
	public static void save(Context context, long bookmarkId, Bitmap bitmap)
	{
		if (bitmap == null || bitmap.isRecycled())
			return;

		if (context == null || bookmarkId < 0)
		{
			bitmap.recycle();
			return;
		}

		final Bitmap copy = bitmap;

		final Context appContext = context.getApplicationContext();
		EXECUTOR.execute(() -> {
			AtomicFile file = fileFor(appContext, bookmarkId);
			FileOutputStream out = null;
			Bitmap toCompress = copy;
			try
			{
				File base = file.getBaseFile();
				File parent = base.getParentFile();
				if (parent != null)
					parent.mkdirs();
				out = file.startWrite();

				toCompress = scaledWithinWidth(copy, MAX_THUMBNAIL_WIDTH_PX);

				if (!toCompress.compress(
						Bitmap.CompressFormat.PNG,
						PNG_QUALITY,
						out))
				{
					throw new IOException("Thumbnail compression failed");
				}

				out.flush();
				file.finishWrite(out);
				publishRevision();
			}
			catch (IOException | IllegalStateException e)
			{
				Log.e(TAG, "Failed to save thumbnail for bookmark " + bookmarkId, e);
				if (out != null)
					file.failWrite(out);
			}
			finally
			{
				if (toCompress != null && toCompress != copy && !toCompress.isRecycled())
					toCompress.recycle();
				copy.recycle();
			}
		});
	}

	/**
	 * Synchronously loads the thumbnail stored for the given bookmark, or
	 * {@code null} if none exists. Safe to call from the main thread for
	 * small images; prefer a background thread when possible.
	 */
	public static Bitmap get(Context context, long bookmarkId)
	{
		if (context == null || bookmarkId < 0)
			return null;

		AtomicFile file = fileFor(context, bookmarkId);
		if (!file.getBaseFile().exists())
			return null;

		try
		{
			return BitmapFactoryWrapper.decode(file);
		}
		catch (IOException | OutOfMemoryError e)
		{
			Log.e(TAG, "Failed to load thumbnail for bookmark " + bookmarkId, e);
			return null;
		}
	}

	/**
	 * Asynchronously removes the thumbnail stored for the given bookmark, if
	 * any.
	 */
	public static void delete(Context context, long bookmarkId)
	{
		if (context == null || bookmarkId < 0)
			return;

		final Context appContext = context.getApplicationContext();
		EXECUTOR.execute(() -> {
			try
			{
				AtomicFile file = fileFor(appContext, bookmarkId);
				if (file.getBaseFile().exists())
				{
					file.delete();
					publishRevision();
				}
			}
			catch (RuntimeException e)
			{
				Log.e(TAG, "Failed to delete thumbnail for bookmark " + bookmarkId, e);
			}
		});
	}

	/**
	 * LiveData observing the number of revision changes; the value is bumped
	 * whenever a thumbnail is stored or removed.
	 */
	public static MutableLiveData<Integer> revision()
	{
		return REVISION;
	}

	private static void publishRevision()
	{
		Integer current = REVISION.getValue();
		REVISION.postValue(current == null ? 1 : current + 1);
	}

	/**
	 * Returns a bitmap scaled down to at most {@code maxWidth} while keeping
	 * the aspect ratio, or the original if it already fits. Never upscales.
	 */
	private static Bitmap scaledWithinWidth(Bitmap source, int maxWidth)
	{
		final int width = source.getWidth();
		final int height = source.getHeight();
		if (width <= 0 || height <= 0 || width <= maxWidth)
			return source;

		final int scaledHeight = Math.max(1, Math.round(height * ((float) maxWidth / width)));
		try
		{
			Bitmap scaled = Bitmap.createScaledBitmap(source, maxWidth, scaledHeight, true);
			return scaled != null ? scaled : source;
		}
		catch (IllegalStateException | OutOfMemoryError e)
		{
			Log.e(TAG, "Failed to scale thumbnail; storing original", e);
			return source;
		}
	}

	private static AtomicFile fileFor(Context context, long bookmarkId)
	{
		File dir = new File(context.getNoBackupFilesDir(), DIRECTORY_NAME);
		return new AtomicFile(new File(dir, "bookmark_" + bookmarkId + ".png"));
	}

	/** Small indirection allowing unit tests to verify decode paths. */
	private static final class BitmapFactoryWrapper
	{
		static Bitmap decode(AtomicFile file) throws IOException
		{
			try (FileInputStream in = file.openRead())
			{
				return BitmapFactory.decodeStream(in);
			}
		}
	}
}
