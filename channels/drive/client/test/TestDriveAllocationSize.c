/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Regression test: the allocation size a server asks for must not end up in the file.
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

#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/file.h>
#include <winpr/nt.h>
#include <winpr/path.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/freerdp.h>
#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/channels/rdpdr.h>

static const char content[] = "0123456789";
#define CONTENT_LENGTH (sizeof(content) - 1)

static DEVICE* device = nullptr;
static HANDLE done = nullptr;

static UINT register_device(DEVMAN* devman, DEVICE* dev)
{
	WINPR_UNUSED(devman);
	device = dev;
	return CHANNEL_RC_OK;
}

static UINT irp_complete(WINPR_ATTR_UNUSED IRP* irp)
{
	(void)SetEvent(done);
	return CHANNEL_RC_OK;
}

static UINT irp_discard(IRP* irp)
{
	irp->IoStatus = STATUS_UNSUCCESSFUL;
	(void)SetEvent(done);
	return CHANNEL_RC_OK;
}

/* Runs one request, the output is positioned after the response header */
static BOOL run_irp(UINT32 major, UINT32 fileId, wStream* input, wStream* output)
{
	/* static: after a timeout the device may still have the request in its queue */
	static DEVMAN devman = { .id_sequence = 1 };
	static IRP irp = WINPR_C_ARRAY_INIT;

	irp.device = device;
	irp.devman = &devman;
	irp.FileId = fileId;
	irp.MajorFunction = major;
	irp.input = input;
	irp.output = output;
	irp.Complete = irp_complete;
	irp.Discard = irp_discard;

	Stream_SealLength(input);
	Stream_ResetPosition(input);
	Stream_ResetPosition(output);
	Stream_Zero(output, RDPDR_DEVICE_IO_RESPONSE_LENGTH);

	(void)ResetEvent(done);
	if (device->IRPRequest(device, &irp) != CHANNEL_RC_OK)
		return FALSE;
	if (WaitForSingleObject(done, 5000) != WAIT_OBJECT_0)
		return FALSE;
	return Stream_SetPosition(output, RDPDR_DEVICE_IO_RESPONSE_LENGTH) &&
	       (irp.IoStatus == STATUS_SUCCESS);
}

static BOOL drive_create(const char* name, UINT32 access, UINT32 disposition, UINT32 options,
                         UINT64 allocationSize, UINT32* fileId)
{
	WCHAR path[64] = WINPR_C_ARRAY_INIT;
	const SSIZE_T length = ConvertUtf8ToWChar(name, path, ARRAYSIZE(path));
	if (length <= 0)
		return FALSE;

	const UINT32 size = (UINT32)((size_t)length + 1) * sizeof(WCHAR);
	BYTE in[256] = WINPR_C_ARRAY_INIT;
	BYTE out[64] = WINPR_C_ARRAY_INIT;
	wStream sin = WINPR_C_ARRAY_INIT;
	wStream sout = WINPR_C_ARRAY_INIT;
	wStream* input = Stream_StaticInit(&sin, in, sizeof(in));
	wStream* output = Stream_StaticInit(&sout, out, sizeof(out));

	Stream_Write_UINT32(input, access);
	Stream_Write_UINT64(input, allocationSize);
	Stream_Write_UINT32(input, FILE_ATTRIBUTE_NORMAL);
	Stream_Write_UINT32(input, FILE_SHARE_READ | FILE_SHARE_WRITE);
	Stream_Write_UINT32(input, disposition);
	Stream_Write_UINT32(input, options);
	Stream_Write_UINT32(input, size);
	Stream_Write(input, path, size);

	if (!run_irp(IRP_MJ_CREATE, 0, input, output))
		return FALSE;
	Stream_Read_UINT32(output, *fileId);
	return TRUE;
}

static BOOL drive_close(UINT32 fileId)
{
	BYTE in[32] = WINPR_C_ARRAY_INIT;
	BYTE out[64] = WINPR_C_ARRAY_INIT;
	wStream sin = WINPR_C_ARRAY_INIT;
	wStream sout = WINPR_C_ARRAY_INIT;
	wStream* input = Stream_StaticInit(&sin, in, sizeof(in));

	Stream_Zero(input, sizeof(in));
	return run_irp(IRP_MJ_CLOSE, fileId, input, Stream_StaticInit(&sout, out, sizeof(out)));
}

static BOOL drive_write(UINT32 fileId)
{
	BYTE in[64] = WINPR_C_ARRAY_INIT;
	BYTE out[64] = WINPR_C_ARRAY_INIT;
	wStream sin = WINPR_C_ARRAY_INIT;
	wStream sout = WINPR_C_ARRAY_INIT;
	wStream* input = Stream_StaticInit(&sin, in, sizeof(in));

	Stream_Write_UINT32(input, CONTENT_LENGTH);
	Stream_Write_UINT64(input, 0); /* Offset */
	Stream_Zero(input, 20);        /* Padding */
	Stream_Write(input, content, CONTENT_LENGTH);
	return run_irp(IRP_MJ_WRITE, fileId, input, Stream_StaticInit(&sout, out, sizeof(out)));
}

static BOOL drive_set_size(UINT32 fileId, UINT32 informationClass, INT64 size)
{
	BYTE in[64] = WINPR_C_ARRAY_INIT;
	BYTE out[64] = WINPR_C_ARRAY_INIT;
	wStream sin = WINPR_C_ARRAY_INIT;
	wStream sout = WINPR_C_ARRAY_INIT;
	wStream* input = Stream_StaticInit(&sin, in, sizeof(in));

	Stream_Write_UINT32(input, informationClass);
	Stream_Write_UINT32(input, 8); /* Length */
	Stream_Zero(input, 24);        /* Padding */
	Stream_Write_INT64(input, size);
	return run_irp(IRP_MJ_SET_INFORMATION, fileId, input,
	               Stream_StaticInit(&sout, out, sizeof(out)));
}

/* The file must have the first 'kept' bytes of the content, then zeros up to 'length' */
static BOOL check_file(const char* what, const char* path, size_t kept, size_t length)
{
	BYTE expect[128] = WINPR_C_ARRAY_INIT;
	BYTE data[128] = WINPR_C_ARRAY_INIT;

	memcpy(expect, content, kept);

	FILE* fp = winpr_fopen(path, "rb");
	if (!fp)
	{
		(void)fprintf(stderr, "%s: file is missing\n", what);
		return FALSE;
	}
	const size_t size = fread(data, 1, sizeof(data), fp);
	(void)fclose(fp);

	if ((size != length) || (memcmp(data, expect, length) != 0))
	{
		(void)fprintf(stderr, "%s: wrong content, %" PRIuz " bytes, expected %" PRIuz "\n", what,
		              size, length);
		return FALSE;
	}
	return TRUE;
}

static BOOL write_content(const char* path)
{
	FILE* fp = winpr_fopen(path, "wb");
	if (!fp)
		return FALSE;
	const size_t written = fwrite(content, 1, CONTENT_LENGTH, fp);
	return (fclose(fp) == 0) && (written == CONTENT_LENGTH);
}

/* A copy announces the size of the file. If it stops early only what was written may be there. */
static BOOL test_create_new(const char* path)
{
	UINT32 id = 0;
	return drive_create("\\file", GENERIC_READ | GENERIC_WRITE, FILE_CREATE, 0, 100, &id) &&
	       check_file("new file", path, 0, 0) && drive_write(id) && drive_close(id) &&
	       check_file("new file after write", path, CONTENT_LENGTH, CONTENT_LENGTH);
}

static BOOL test_open_existing(const char* path, UINT32 access, UINT32 disposition)
{
	UINT32 id = 0;
	return write_content(path) && drive_create("\\file", access, disposition, 0, 5, &id) &&
	       drive_close(id) && check_file("opened file", path, CONTENT_LENGTH, CONTENT_LENGTH);
}

static BOOL test_create_directory(void)
{
	UINT32 id = 0;
	return drive_create("\\dir", GENERIC_READ, FILE_CREATE, FILE_DIRECTORY_FILE, 100, &id) &&
	       drive_close(id);
}

static BOOL test_set_size(const char* path, UINT32 informationClass, INT64 size, size_t kept,
                          size_t length)
{
	UINT32 id = 0;
	return write_content(path) &&
	       drive_create("\\file", GENERIC_READ | GENERIC_WRITE, FILE_OPEN, 0, 0, &id) &&
	       drive_set_size(id, informationClass, size) && drive_close(id) &&
	       check_file("resized file", path, kept, length);
}

static BOOL test_set_negative_size(const char* path)
{
	UINT32 id = 0;
	return write_content(path) &&
	       drive_create("\\file", GENERIC_READ | GENERIC_WRITE, FILE_OPEN, 0, 0, &id) &&
	       !drive_set_size(id, FileAllocationInformation, -1) && drive_close(id) &&
	       check_file("negative size", path, CONTENT_LENGTH, CONTENT_LENGTH);
}

#define RUN(test)                                         \
	do                                                    \
	{                                                     \
		if (!(test))                                      \
		{                                                 \
			(void)fprintf(stderr, "FAILED: %s\n", #test); \
			rc = -1;                                      \
		}                                                 \
	} while (0)

int TestDriveAllocationSize(int argc, char* argv[])
{
	int rc = -1;
	char name[64] = WINPR_C_ARRAY_INIT;
	char* base = nullptr;
	char* path = nullptr;
	freerdp* instance = nullptr;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	PDEVICE_SERVICE_ENTRY entry =
	    WINPR_FUNC_PTR_CAST(freerdp_channels_load_static_addin_entry("drive", nullptr, nullptr,
	                                                                 FREERDP_ADDIN_CHANNEL_DEVICE),
	                        PDEVICE_SERVICE_ENTRY);
	if (!entry)
		return -1;

	(void)_snprintf(name, sizeof(name), "TestDriveAllocationSize-%" PRIu32 "-%" PRIu64,
	                GetCurrentProcessId(), GetTickCount64());
	base = GetKnownSubPath(KNOWN_PATH_TEMP, name);
	if (!base || !winpr_PathMakePath(base, nullptr))
		goto fail;
	path = GetCombinedPath(base, "file");
	done = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	instance = freerdp_new();
	if (!path || !done || !instance || !freerdp_context_new(instance))
		goto fail;

	{
		char driveName[] = "test";
		RDPDR_DRIVE drive = { .device = { .Type = RDPDR_DTYP_FILESYSTEM, .Name = driveName },
			                  .Path = base };
		DEVICE_SERVICE_ENTRY_POINTS points = { .RegisterDevice = register_device,
			                                   .device = &drive.device,
			                                   .rdpcontext = instance->context };
		if ((entry(&points) != CHANNEL_RC_OK) || !device)
			goto fail;
	}

	rc = 0;
	RUN(test_create_new(path));
	RUN(test_open_existing(path, GENERIC_READ | GENERIC_WRITE, FILE_OPEN));
	RUN(test_open_existing(path, GENERIC_READ | GENERIC_WRITE, FILE_OPEN_IF));

	/* more than the file has: only space is reserved, less: the file is truncated */
	RUN(test_set_size(path, FileAllocationInformation, 100, CONTENT_LENGTH, CONTENT_LENGTH));
	RUN(test_set_size(path, FileAllocationInformation, 10, CONTENT_LENGTH, CONTENT_LENGTH));
	RUN(test_set_size(path, FileAllocationInformation, 4, 4, 4));
	RUN(test_set_size(path, FileAllocationInformation, 0, 0, 0));
	RUN(test_set_negative_size(path));

	/* the end of the file does move both ways */
	RUN(test_set_size(path, FileEndOfFileInformation, 100, CONTENT_LENGTH, 100));
	RUN(test_set_size(path, FileEndOfFileInformation, 4, 4, 4));

	/* nothing to write to, these used to end the session */
	RUN(test_open_existing(path, GENERIC_READ, FILE_OPEN));
	RUN(test_create_directory());

fail:
	if (device)
		(void)device->Free(device);
	if (instance)
	{
		freerdp_context_free(instance);
		freerdp_free(instance);
	}
	if (done)
		(void)CloseHandle(done);
	if (base)
		(void)winpr_RemoveDirectory_RecursiveA(base);
	free(path);
	free(base);
	return rc;
}
