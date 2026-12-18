
#include <stdio.h>
#include <winpr/crt.h>
#include <winpr/handle.h>
#include <winpr/file.h>
#include <winpr/path.h>
#include <winpr/tchar.h>
#include <winpr/collections.h>
#include <winpr/windows.h>

#define TEST_MAX_PATH 4096

static const CHAR testFile1A[] = "TestFile1A";

static BOOL create_fileA(const char* FilePath)
{
	HANDLE hdl = winpr_CreateFile(FilePath, GENERIC_ALL, 0, nullptr, CREATE_ALWAYS,
	                              FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hdl == INVALID_HANDLE_VALUE)
		return FALSE;
	(void)CloseHandle(hdl);
	return TRUE;
}

static BOOL create_fileW(const WCHAR* FilePath)
{
	HANDLE hdl = CreateFileW(FilePath, GENERIC_ALL, 0, nullptr, CREATE_ALWAYS,
	                         FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hdl == INVALID_HANDLE_VALUE)
		return FALSE;
	(void)CloseHandle(hdl);
	return TRUE;
}

static BOOL create_layout_files(size_t level, const char* BasePath, wArrayList* files)
{
	BOOL rc = TRUE;
	for (size_t x = 0; x < 10; x++)
	{
		CHAR FilePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
		strncpy(FilePath, BasePath, ARRAYSIZE(FilePath));

		CHAR name[64] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(name, ARRAYSIZE(name), "%zd-TestFile%zd", level, x);
		if (FAILED(NativePathCchAppendA(FilePath, TEST_MAX_PATH, name)))
			rc = FALSE;

		if (create_fileA(FilePath))
		{
			if (!ArrayList_Append(files, FilePath))
				rc = FALSE;
		}
	}
	return rc;
}

static BOOL create_layout_directories(size_t level, size_t max_level, const char* BasePath,
                                      wArrayList* files)
{
	if (level >= max_level)
		return TRUE;

	CHAR FilePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	strncpy(FilePath, BasePath, ARRAYSIZE(FilePath));
	if (FAILED(PathCchConvertStyleA(FilePath, ARRAYSIZE(FilePath), PATH_STYLE_NATIVE)))
		return FALSE;
	if (!winpr_PathMakePath(FilePath, nullptr))
		return FALSE;
	ArrayList_Append(files, FilePath);

	if (!create_layout_files(level + 1, BasePath, files))
		return FALSE;

	for (size_t x = 0; x < 10; x++)
	{
		CHAR CurFilePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
		strncpy(CurFilePath, FilePath, ARRAYSIZE(CurFilePath));

		if (FAILED(PathCchConvertStyleA(CurFilePath, ARRAYSIZE(CurFilePath), PATH_STYLE_NATIVE)))
			return FALSE;

		CHAR name[64] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(name, ARRAYSIZE(name), "%zd-TestPath%zd", level, x);
		if (FAILED(NativePathCchAppendA(CurFilePath, TEST_MAX_PATH, name)))
			return FALSE;

		if (!create_layout_directories(level + 1, max_level, CurFilePath, files))
			return FALSE;
	}
	return TRUE;
}

static BOOL create_layout(const char* BasePath, wArrayList* files)
{
	CHAR BasePathNative[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	memcpy(BasePathNative, BasePath, sizeof(BasePathNative));
	if (FAILED(PathCchConvertStyleA(BasePathNative, ARRAYSIZE(BasePathNative), PATH_STYLE_NATIVE)))
		return FALSE;

	return create_layout_directories(0, 3, BasePathNative, files);
}

static void cleanup_layout(const char* BasePath)
{
	winpr_RemoveDirectory_RecursiveA(BasePath);
}

static BOOL find_first_file_success(const char* FilePath)
{
	BOOL rc = FALSE;
	WIN32_FIND_DATAA FindData = WINPR_C_ARRAY_INIT;
	HANDLE hFind = FindFirstFileA(FilePath, &FindData);
	if (hFind == INVALID_HANDLE_VALUE)
	{
		printf("FindFirstFile failure: %s (INVALID_HANDLE_VALUE -1)\n", FilePath);
		goto fail;
	}

	printf("FindFirstFile: %s\n", FindData.cFileName);

	if (strcmp(FindData.cFileName, testFile1A) != 0)
	{
		printf("FindFirstFile failure: Expected: %s, Actual: %s\n", testFile1A, FindData.cFileName);
		goto fail;
	}
	rc = TRUE;
fail:
	if (hFind != INVALID_HANDLE_VALUE)
		FindClose(hFind);
	return rc;
}

static BOOL list_directory_dot(const char* BasePath, wArrayList* files)
{
	BOOL rc = FALSE;
	CHAR BasePathDot[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	memcpy(BasePathDot, BasePath, ARRAYSIZE(BasePathDot));
	if (FAILED(PathCchConvertStyleA(BasePathDot, ARRAYSIZE(BasePathDot), PATH_STYLE_NATIVE)))
		return FALSE;
	if (FAILED(NativePathCchAppendA(BasePathDot, TEST_MAX_PATH, ".")))
		return FALSE;
	WIN32_FIND_DATAA FindData = WINPR_C_ARRAY_INIT;
	HANDLE hFind = FindFirstFileA(BasePathDot, &FindData);
	if (hFind == INVALID_HANDLE_VALUE)
		return FALSE;
	size_t count = 0;
	do
	{
		count++;
		if (strcmp(FindData.cFileName, ".") != 0)
			goto fail;
	} while (FindNextFile(hFind, &FindData));

	rc = TRUE;
fail:
	FindClose(hFind);

	if (count != 1)
		return FALSE;
	return rc;
}

static BOOL list_directory_star(const char* BasePath, wArrayList* files)
{
	CHAR BasePathDot[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	memcpy(BasePathDot, BasePath, ARRAYSIZE(BasePathDot));

	if (FAILED(PathCchConvertStyleA(BasePathDot, ARRAYSIZE(BasePathDot), PATH_STYLE_NATIVE)))
		return FALSE;

	if (FAILED(NativePathCchAppendA(BasePathDot, TEST_MAX_PATH, "*")))
		return FALSE;

	WIN32_FIND_DATAA FindData = WINPR_C_ARRAY_INIT;
	HANDLE hFind = FindFirstFileA(BasePathDot, &FindData);
	if (hFind == INVALID_HANDLE_VALUE)
		return FALSE;
	size_t count = 0;
	size_t dotcount = 0;
	size_t dotdotcount = 0;
	do
	{
		if (strcmp(FindData.cFileName, ".") == 0)
			dotcount++;
		else if (strcmp(FindData.cFileName, "..") == 0)
			dotdotcount++;
		else
			count++;
	} while (FindNextFile(hFind, &FindData));
	FindClose(hFind);

	const char sep = PathGetSeparatorA(PATH_STYLE_NATIVE);
	size_t fcount = 0;
	const size_t baselen = strlen(BasePath);
	const size_t total = ArrayList_Count(files);
	for (size_t x = 0; x < total; x++)
	{
		const char* path = ArrayList_GetItem(files, x);
		const size_t pathlen = strlen(path);
		if (pathlen < baselen)
			continue;
		const char* skip = &path[baselen];
		if (*skip == sep)
			skip++;
		const char* end = strrchr(skip, sep);
		if (end)
			continue;
		fcount++;
	}

	return (fcount == count);
}

static BOOL find_first_file_fail(const char* FilePath)
{
	WIN32_FIND_DATAA FindData = WINPR_C_ARRAY_INIT;
	HANDLE hFind = FindFirstFileA(FilePath, &FindData);
	if (hFind == INVALID_HANDLE_VALUE)
		return TRUE;

	FindClose(hFind);
	return FALSE;
}

static int TestFileFindFirstFileA(const char* str)
{
	int rc = -1;

	printf("[%s] basepath: '%s'\n", __func__, str);
	if (!str)
		return -1;

	CHAR BasePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;

	strncpy(BasePath, str, ARRAYSIZE(BasePath));

	const size_t length = strnlen(BasePath, TEST_MAX_PATH - 1);

	CHAR FilePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	CopyMemory(FilePath, BasePath, length * sizeof(CHAR));

	if (FAILED(PathCchConvertStyleA(BasePath, length, PATH_STYLE_WINDOWS)))
		return -2;

	wArrayList* files = ArrayList_New(FALSE);
	if (!files)
		return -3;
	wObject* obj = ArrayList_Object(files);
	obj->fnObjectFree = winpr_ObjectStringFree;
	obj->fnObjectNew = winpr_ObjectStringClone;

	if (!create_layout(BasePath, files))
		goto fail;

	if (FAILED(NativePathCchAppendA(FilePath, TEST_MAX_PATH, testFile1A)))
		goto fail;

	printf("Finding file: %s\n", FilePath);

	if (!find_first_file_fail(FilePath))
		goto fail;

	if (!create_fileA(FilePath))
		goto fail;

	if (!find_first_file_success(FilePath))
		goto fail;

	CHAR BasePathInvalid[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(BasePathInvalid, ARRAYSIZE(BasePathInvalid), "%s\\", BasePath);

	if (!find_first_file_fail(BasePathInvalid))
		goto fail;

	/* A pattern longer than any file name must be rejected, not matched
	 * against the directory entries */
	CHAR LongPattern[3 * MAX_PATH + 2] = WINPR_C_ARRAY_INIT;
	LongPattern[0] = '*';
	for (size_t x = 1; x + 2 < ARRAYSIZE(LongPattern); x += 2)
	{
		LongPattern[x] = '~';
		LongPattern[x + 1] = '?';
	}

	CHAR FilePathLong[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	strncpy(FilePathLong, str, ARRAYSIZE(FilePathLong) - 1);
	if (FAILED(NativePathCchAppendA(FilePathLong, TEST_MAX_PATH, LongPattern)))
		goto fail;

	if (!find_first_file_fail(FilePathLong))
		goto fail;

	if (!list_directory_dot(BasePath, files))
		goto fail;

	if (!list_directory_star(BasePath, files))
		goto fail;

	rc = 0;
fail:
	winpr_DeleteFile(FilePath);
	cleanup_layout(BasePath);
	ArrayList_Free(files);
	return rc;
}

WINPR_ATTR_FORMAT_ARG(1, 0)
static int printf1W(const char* WINPR_FORMAT_ARG fmt, const WCHAR* arg1)
{
	char* var1 = ConvertWCharToUtf8Alloc(arg1, nullptr);
	const int rc = printf(fmt, var1);
	free(var1);
	return rc;
}

WINPR_ATTR_FORMAT_ARG(1, 0)
static int printf2W(const char* WINPR_FORMAT_ARG fmt, const WCHAR* arg1, const WCHAR* arg2)
{
	char* var1 = ConvertWCharToUtf8Alloc(arg1, nullptr);
	char* var2 = ConvertWCharToUtf8Alloc(arg2, nullptr);
	const int rc = printf(fmt, var1, var2);
	free(var1);
	free(var2);
	return rc;
}

static int TestFileFindFirstFileW(const char* str)
{
	WCHAR buffer[32] = WINPR_C_ARRAY_INIT;
	const WCHAR* testFile1W = InitializeConstWCharFromUtf8("TestFile1W", buffer, ARRAYSIZE(buffer));
	int rc = -1;
	if (!str)
		return -1;

	WCHAR BasePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;

	printf("[%s] basepath: '%s'\n", __func__, str);
	(void)ConvertUtf8ToWChar(str, BasePath, ARRAYSIZE(BasePath));

	const size_t length = _wcsnlen(BasePath, TEST_MAX_PATH - 1);

	WCHAR FilePath[TEST_MAX_PATH] = WINPR_C_ARRAY_INIT;
	CopyMemory(FilePath, BasePath, length * sizeof(WCHAR));

	HANDLE hFind = INVALID_HANDLE_VALUE;
	if (FAILED(PathCchConvertStyleW(BasePath, length, PATH_STYLE_WINDOWS)))
		goto fail;
	if (FAILED(NativePathCchAppendW(FilePath, TEST_MAX_PATH, testFile1W)))
		goto fail;

	if (!create_fileW(FilePath))
		goto fail;

	printf1W("Finding file: %s\n", FilePath);

	WIN32_FIND_DATAW FindData = WINPR_C_ARRAY_INIT;
	hFind = FindFirstFileW(FilePath, &FindData);

	if (hFind == INVALID_HANDLE_VALUE)
	{
		printf1W("FindFirstFile failure: %s (INVALID_HANDLE_VALUE -1)\n", FilePath);
		goto fail;
	}

	printf1W("FindFirstFile: %s\n", FindData.cFileName);

	if (_wcscmp(FindData.cFileName, testFile1W) != 0)
	{
		printf2W("FindFirstFile failure: Expected: %s, Actual: %s\n", testFile1W,
		         FindData.cFileName);
		goto fail;
	}

	rc = 0;
fail:
	if (!DeleteFileW(FilePath))
		rc = -1;
	FindClose(hFind);
	return rc;
}

int TestFileFindFirstFile(int argc, char* argv[])
{
	char* str = GetKnownSubPath(KNOWN_PATH_TEMP, "TestFileFindFirstFile");
	if (!str)
		return -23;

	cleanup_layout(str);

	int rc1 = -1;
	int rc2 = -1;
	if (winpr_PathMakePath(str, nullptr))
	{
		rc1 = TestFileFindFirstFileA(str);
		rc2 = TestFileFindFirstFileW(str);
		winpr_RemoveDirectory(str);
	}
	free(str);
	return rc1 + rc2;
}
