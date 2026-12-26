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

package com.freerdp.freerdpcore.application;

import android.graphics.Bitmap;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;

import com.freerdp.freerdpcore.data.BookmarkThumbnailStore;

import java.util.concurrent.atomic.AtomicBoolean;

import androidx.annotation.Nullable;

/**
 * Takes a one-shot screenshot of a session a few seconds after it has
 * connected and stores it as the thumbnail of the session's bookmark.
 *
 * The capture is scheduled on the main-looper handler and copies the
 * surface's bitmap; it must complete before the session is torn down in
 * {@code SessionActivity.onDestroy()}.
 */
public final class SessionThumbnailCapture
{
	private static final String TAG = "SessionThumbnailCapture";

	/** Delay between the session being connected and the snapshot. */
	static final long CAPTURE_DELAY_MS = 5000;

	private final Handler handler;
	private final AtomicBoolean scheduled = new AtomicBoolean(false);
	private final Runnable captureRunnable = () -> captureNow(GlobalApp.get());

	/** Session/bookmark ids of the pending capture, {@code -1} when idle. */
	private long pendingSessionId = -1;
	private long pendingBookmarkId = -1;

	public SessionThumbnailCapture()
	{
		this(new Handler(Looper.getMainLooper()));
	}

	SessionThumbnailCapture(Handler handler)
	{
		this.handler = handler;
	}

	/**
	 * Schedules the one-shot capture for the given session. Only the first
	 * call has an effect; later calls are ignored until {@link #cancel()}.
	 *
	 * @param sessionId session instance id, used to look the session up
	 * @param bookmarkId bookmark the thumbnail belongs to
	 */
	public void schedule(long sessionId, long bookmarkId)
	{
		if (sessionId < 0 || bookmarkId < 0)
			return;
		if (!scheduled.compareAndSet(false, true))
			return;

		pendingSessionId = sessionId;
		pendingBookmarkId = bookmarkId;
		handler.postDelayed(captureRunnable, CAPTURE_DELAY_MS);
	}

	public void cancel()
	{
		handler.removeCallbacks(captureRunnable);
		scheduled.set(false);
		pendingSessionId = -1;
		pendingBookmarkId = -1;
	}

	void captureNow(GlobalApp app)
	{
		if (app == null || pendingSessionId < 0 || pendingBookmarkId < 0)
			return;

		SessionState session = app.getSession(pendingSessionId);
		long bookmarkId = pendingBookmarkId;
		pendingSessionId = -1;
		pendingBookmarkId = -1;

		if (session == null || session.getSurface() == null)
			return;

		Bitmap copy = copySurface(session.getSurface().getBitmap());
		if (copy == null)
			return;

		BookmarkThumbnailStore.save(app, bookmarkId, copy);
	}

	/**
	 * Copies the current session surface into a thumbnail for the given
	 * bookmark. Must be invoked while the session is still alive.
	 *
	 * @return the copied bitmap, or {@code null} when no bitmap is available
	 */
	@Nullable
	static Bitmap copySurface(@Nullable Bitmap surface)
	{
		if (surface == null || surface.isRecycled())
			return null;

		final int width = surface.getWidth();
		final int height = surface.getHeight();

		if (width <= 0 || height <= 0)
			return null;

		final float scale = Math.min(
				1.0f, 320.0f / Math.max(width, height)
		);

		final int targetWidth =
				Math.max(1, Math.round(width * scale));

		final int targetHeight =
				Math.max(1, Math.round(height * scale));

		Bitmap thumbnail = null;

		try
		{
			thumbnail = Bitmap.createBitmap(
					targetWidth,
					targetHeight,
					Bitmap.Config.ARGB_8888
			);

			Canvas canvas = new Canvas(thumbnail);
			Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);

			canvas.drawBitmap(
					surface,
					null,
					new Rect(0, 0, targetWidth, targetHeight),
					paint
			);

			return thumbnail;
		}
		catch (OutOfMemoryError | IllegalStateException |
			   IllegalArgumentException e)
		{
			if (thumbnail != null)
				thumbnail.recycle();

			Log.e(TAG, "Failed to capture session thumbnail", e);
			return null;
		}
	}
}
