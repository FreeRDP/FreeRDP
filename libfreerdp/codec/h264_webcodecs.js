/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * H.264 decoding with the browser's WebCodecs API (Emscripten builds)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* JavaScript side of h264_webcodecs.c, linked with --js-library. Runs on the main browser
 * thread. */

/* Turns an RGB frame back into full resolution Y'CbCr planes. Browsers that return RGB
 * (Firefox) convert with the colour description of the stream. The HEVC 4:4:4 streams of
 * Windows servers label their Y'CbCr samples as GBR (matrix_coefficients 0), so with gbr set
 * the red, green and blue channels hold Cr, Y and Cb unchanged. Other streams were converted
 * to RGB: convert back to BT.709 full range, which h264.c converts to the surface again. */
function h264_wc_copy_rgb(frame, t, order)
{
	const w = frame.visibleRect.width, h = frame.visibleRect.height;
	const tmp = new Uint8Array(frame.allocationSize());
	return frame.copyTo(tmp).then((layout) => {
		const heap = HEAPU8;
		const [ri, gi, bi] = order;
		for (let r = 0; r < h; r++)
		{
			const src = layout[0].offset + r * layout[0].stride;
			const py = t.y + r * t.ys, pu = t.u + r * t.cs, pv = t.v + r * t.cs;
			for (let x = 0; x < w; x++)
			{
				const s = src + 4 * x;
				const R = tmp[s + ri], G = tmp[s + gi], B = tmp[s + bi];
				if (t.gbr)
				{
					heap[py + x] = G;
					heap[pu + x] = B;
					heap[pv + x] = R;
					continue;
				}
				/* BT.709: Kr 0.2126, Kb 0.0722, 16 bit fixed point */
				const Y = 13933 * R + 46871 * G + 4732 * B;
				const cb = ((B * 65536 - Y) * 0.5389 + 8421376) >> 16;
				const cr = ((R * 65536 - Y) * 0.635 + 8421376) >> 16;
				heap[py + x] = (Y + 32768) >> 16;
				heap[pu + x] = cb < 0 ? 0 : (cb > 255 ? 255 : cb);
				heap[pv + x] = cr < 0 ? 0 : (cr > 255 ? 255 : cr);
			}
		}
		return 3;
	});
}

/* Copies frame into the planes t (y, u, v, ys, cs, gbr), whose chroma planes have full
 * resolution; resolves with 1 for a 4:2:0 picture, 3 for a 4:4:4 one, or -4 for an
 * unsupported pixel format. */
function h264_wc_copy(frame, t)
{
	const w = frame.visibleRect.width, h = frame.visibleRect.height;
	const cw = (w + 1) >> 1, ch = (h + 1) >> 1;
	if (frame.format === "I444")
	{
		const view = HEAPU8.subarray(t.y, t.v + t.cs * h);
		return frame
		    .copyTo(view, {
			    layout: [
				    { offset: 0, stride: t.ys }, { offset: t.u - t.y, stride: t.cs },
				    { offset: t.v - t.y, stride: t.cs }
			    ]
		    })
		    .then(() => 3);
	}
	/* byte offsets of red, green and blue */
	if ((frame.format === "RGBX") || (frame.format === "RGBA"))
		return h264_wc_copy_rgb(frame, t, [0, 1, 2]);
	if ((frame.format === "BGRX") || (frame.format === "BGRA"))
		return h264_wc_copy_rgb(frame, t, [2, 1, 0]);
	if (frame.format === "I420")
	{
		const view = HEAPU8.subarray(t.y, t.v + t.cs * ch);
		return frame
		    .copyTo(view, {
			    layout: [
				    { offset: 0, stride: t.ys }, { offset: t.u - t.y, stride: t.cs },
				    { offset: t.v - t.y, stride: t.cs }
			    ]
		    })
		    .then(() => 1);
	}
	if (frame.format !== "NV12")
		return Promise.resolve(-4);
	/* Hardware decoders return NV12, which copyTo can't split (it converts to RGB only). The
	 * luma goes to its plane and the interleaved chroma into the V plane, which has room for
	 * it (full resolution, see h264_webcodecs.c); the pairs are then split in place, front to
	 * back: V byte x of a row is written after pair x / 2 (bytes 2x and 2x + 1) was read. */
	const view = HEAPU8.subarray(t.y, t.v + t.cs * ch);
	return frame
	    .copyTo(view,
	            { layout: [{ offset: 0, stride: t.ys }, { offset: t.v - t.y, stride: t.cs }] })
	    .then(() => {
		    const heap = HEAPU8;
		    for (let r = 0; r < ch; r++)
		    {
			    const pv = t.v + r * t.cs, pu = t.u + r * t.cs;
			    for (let x = 0; x < cw; x++)
			    {
				    const cb = heap[pv + 2 * x], cr = heap[pv + 2 * x + 1];
				    heap[pu + x] = cb;
				    heap[pv + x] = cr;
			    }
		    }
		    return 1;
	    });
}

/* Opens a decoder slot once the browser has confirmed it can decode the codec of the probe
 * string at all (H.264 or HEVC, cached per codec string). */
function h264_wc_js_open(ctx, handle, probe)
{
	const reg = (Module.freerdpH264 =
	                 Module.freerdpH264 || { next: 1, decoders: new Map(), supported: new Map() });
	const codec = UTF8ToString(probe);
	const finish = (ok) => {
		reg.supported.set(codec, ok);
		HEAP32[handle >>> 2] = 0;
		if (ok)
		{
			const h = reg.next++;
			reg.decoders.set(h, { decoder: null, pending: null, frame: null, ts: 0 });
			HEAP32[handle >>> 2] = h;
		}
		_freerdp_h264_wc_finish(ctx);
	};
	if (reg.supported.has(codec))
		return finish(reg.supported.get(codec));
	if (typeof VideoDecoder !== "function" || typeof EncodedVideoChunk !== "function")
		return finish(false);
	VideoDecoder.isConfigSupported({ codec }).then((s) => finish(!!s.supported),
	                                               () => finish(false));
}

function h264_wc_js_close(handle)
{
	const reg = Module.freerdpH264;
	const d = reg?.decoders.get(handle);
	if (!d)
		return;
	try
	{
		d.decoder?.close();
	}
	catch (e)
	{
	}
	d.frame?.close();
	reg.decoders.delete(handle);
}

/* Stores the result in *rc and completes asynchronously through _freerdp_h264_wc_finish. */
function h264_wc_js_decode(ctx, handle, src, size, key, codec, y, u, v, ys, cs, gbr, maxWidth,
                           maxHeight, dim, rc)
{
	size >>>= 0;
	ys >>>= 0;
	cs >>>= 0;
	maxWidth >>>= 0;
	maxHeight >>>= 0;
	const finish = (r) => {
		HEAP32[rc >>> 2] = r;
		_freerdp_h264_wc_finish(ctx);
	};
	const reg = Module.freerdpH264;
	const d = reg?.decoders.get(handle);
	if (!d)
		return finish(-1);

	if (!d.decoder || d.decoder.state === "closed")
	{
		if (!key)
			return finish(0); /* WebCodecs must start with a key frame: drop until one arrives */
		d.decoder = new VideoDecoder({
			output: (frame) => {
			    const p = d.pending;
			    d.pending = null;
			    if (!p)
			    {
				    frame.close();
				    return;
			    }
			    clearTimeout(p.timer);
			    const w = frame.visibleRect.width, h = frame.visibleRect.height;
			    HEAP32[p.dim >>> 2] = w;
			    HEAP32[(p.dim >>> 2) + 1] = h;
			    if (w > p.maxWidth || h > p.maxHeight)
			    {
				    d.frame?.close();
				    d.frame = frame; /* kept for h264_wc_js_copy once the planes are larger */
				    return p.finish(2);
			    }
			    Promise.resolve()
			        .then(() => h264_wc_copy(frame, p))
			        .then(
			            (r) => {
				            frame.close();
				            p.finish(r);
			            },
			            (e) => {
				            frame.close();
				            console.error("[h264-webcodecs] copyTo", e);
				            p.finish(-3);
			            });
			},
			error: (e) => {
			    console.error("[h264-webcodecs] decoder error", e);
			    const p = d.pending;
			    d.pending = null;
			    if (p)
			    {
				    clearTimeout(p.timer);
				    p.finish(-2);
			    }
			}
		});
		try
		{
			/* no description: the stream is Annex B with in-band SPS/PPS */
			d.decoder.configure({
				codec: UTF8ToString(codec),
				optimizeForLatency: true,
				hardwareAcceleration: "no-preference"
			});
		}
		catch (e)
		{
			console.error("[h264-webcodecs] configure", e);
			d.decoder = null;
			return finish(-2);
		}
	}

	d.pending = {
		y,
		u,
		v,
		ys,
		cs,
		gbr,
		maxWidth,
		maxHeight,
		dim,
		finish,
		/* low-latency streams release each frame at once; never hang the worker if not */
		timer: setTimeout(
		    () => {
		        if (d.pending)
		        {
			        d.pending = null;
			        finish(0);
		        }
		    },
		    1000)
	};
	try
	{
		const data = HEAPU8.slice(src, src + size); /* EncodedVideoChunk copies; avoid SAB views */
		d.decoder.decode(
		    new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp: d.ts++, data }));
	}
	catch (e)
	{
		console.error("[h264-webcodecs] decode", e);
		clearTimeout(d.pending.timer);
		d.pending = null;
		finish(-2);
	}
}

/* Copies the frame kept by h264_wc_js_decode after the planes were enlarged. */
function h264_wc_js_copy(ctx, handle, y, u, v, ys, cs, gbr, rc)
{
	ys >>>= 0;
	cs >>>= 0;
	const finish = (r) => {
		HEAP32[rc >>> 2] = r;
		_freerdp_h264_wc_finish(ctx);
	};
	const reg = Module.freerdpH264;
	const d = reg?.decoders.get(handle);
	const frame = d?.frame;
	if (!frame)
		return finish(-1);
	d.frame = null;
	Promise.resolve()
	    .then(() => h264_wc_copy(frame, { y, u, v, ys, cs, gbr }))
	    .then(
	        (r) => {
		        frame.close();
		        finish(r);
	        },
	        (e) => {
		        frame.close();
		        console.error("[h264-webcodecs] copyTo", e);
		        finish(-3);
	        });
}

addToLibrary({
	$h264_wc_copy_rgb: h264_wc_copy_rgb,
	$h264_wc_copy: h264_wc_copy,
	$h264_wc_copy__deps: ["$h264_wc_copy_rgb"],
	h264_wc_js_open,
	h264_wc_js_open__sig: "vppp",
	h264_wc_js_open__deps: ["$UTF8ToString", "freerdp_h264_wc_finish"],
	h264_wc_js_close,
	h264_wc_js_close__sig: "vi",
	h264_wc_js_decode,
	h264_wc_js_decode__sig: "vpipiippppiiiiipp",
	h264_wc_js_decode__deps: ["$h264_wc_copy", "$UTF8ToString", "freerdp_h264_wc_finish"],
	h264_wc_js_copy,
	h264_wc_js_copy__sig: "vpipppiiip",
	h264_wc_js_copy__deps: ["$h264_wc_copy", "freerdp_h264_wc_finish"],
});
