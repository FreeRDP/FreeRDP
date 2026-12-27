/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * JSON parser wrapper
 *
 * Copyright 2024 Armin Novak <anovak@thincast.com>
 * Copyright 2024 Thincast Technologies GmbH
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
#include <math.h>
#include <errno.h>
#include <string.h>

#include <winpr/file.h>
#include <winpr/json.h>
#include <winpr/assert.h>
#include <winpr/string.h>

#if !defined(WITH_CJSON)
#error "This file must only be compiled when cJSON is enabled"
#endif
#include <cjson/cJSON.h>

#if defined(WITH_CJSON)
#if CJSON_VERSION_MAJOR == 1
#if (CJSON_VERSION_MINOR < 7) || ((CJSON_VERSION_MINOR == 7) && (CJSON_VERSION_PATCH < 13))
#define USE_CJSON_COMPAT
#endif
#endif
#endif

static WINPR_TLS char lasterror[256] = WINPR_C_ARRAY_INIT;

/* cJSON_GetErrorPtr() points into the parsed buffer, so copy the remaining text. */
static cJSON* updateError(cJSON* json, const char* value, size_t length)
{
	lasterror[0] = '\0';
	if (!json)
	{
		const char* error = cJSON_GetErrorPtr();
		if (value && error && (error >= value) && (error <= value + length))
		{
			size_t len = length - (size_t)(error - value);
			if (len >= sizeof(lasterror))
				len = sizeof(lasterror) - 1;
			memcpy(lasterror, error, len);
			lasterror[len] = '\0';
		}
	}
	return json;
}

#if defined(USE_CJSON_COMPAT)
static double cJSON_GetNumberValue(const cJSON* prop)
{
#ifndef NAN
#ifdef _WIN32
#define NAN sqrt(-1.0)
#define COMPAT_NAN_UNDEF
#else
#define NAN 0.0 / 0.0
#define COMPAT_NAN_UNDEF
#endif
#endif

	if (!cJSON_IsNumber(prop))
		return NAN;
	/* cJSON_GetStringValue() returns NULL for numbers, so use the value that
	 * cJSON already parsed instead of trying to re-parse a string. */
	return prop->valuedouble;

#ifdef COMPAT_NAN_UNDEF
#undef NAN
#endif
}
#endif

int WINPR_JSON_version(char* buffer, size_t len)
{
	return _snprintf(buffer, len, "cJSON %s", cJSON_Version());
}

WINPR_JSON* WINPR_JSON_Parse(const char* value)
{
	return updateError(cJSON_Parse(value), value, value ? strlen(value) : 0);
}

WINPR_JSON* WINPR_JSON_ParseWithLength(const char* value, size_t buffer_length)
{
#if defined(USE_CJSON_COMPAT)
	if (!value)
		return nullptr;

	/* cJSON_Parse requires a '\0' terminated string */
	const size_t slen = strnlen(value, buffer_length);
	char* copy = strndup(value, slen);
	if (!copy)
		return nullptr;
	cJSON* json = updateError(cJSON_Parse(copy), copy, slen);
	free(copy);
	return json;
#else
	return updateError(cJSON_ParseWithLength(value, buffer_length), value, buffer_length);
#endif
}

void WINPR_JSON_Delete(WINPR_JSON* item)
{
	cJSON_Delete((cJSON*)item);
}

WINPR_JSON* WINPR_JSON_GetArrayItem(const WINPR_JSON* array, size_t index)
{
	WINPR_ASSERT(index <= INT_MAX);
	return cJSON_GetArrayItem((const cJSON*)array, (INT)index);
}

size_t WINPR_JSON_GetArraySize(const WINPR_JSON* array)
{
	const int rc = cJSON_GetArraySize((const cJSON*)array);
	if (rc <= 0)
		return 0;
	return (size_t)rc;
}

WINPR_JSON* WINPR_JSON_GetObjectItem(const WINPR_JSON* object, const char* string)
{
	return cJSON_GetObjectItem((const cJSON*)object, string);
}

WINPR_JSON* WINPR_JSON_GetObjectItemCaseSensitive(const WINPR_JSON* object, const char* string)
{
	return cJSON_GetObjectItemCaseSensitive((const cJSON*)object, string);
}

BOOL WINPR_JSON_HasObjectItem(const WINPR_JSON* object, const char* string)
{
	return cJSON_HasObjectItem((const cJSON*)object, string);
}

const char* WINPR_JSON_GetErrorPtr(void)
{
	return lasterror;
}

const char* WINPR_JSON_GetStringValue(WINPR_JSON* item)
{
	return cJSON_GetStringValue((cJSON*)item);
}

double WINPR_JSON_GetNumberValue(const WINPR_JSON* item)
{
	return cJSON_GetNumberValue((const cJSON*)item);
}

INT64 WINPR_JSON_GetIntegerValue(const WINPR_JSON* item)
{
	const double d = WINPR_JSON_GetNumberValue(item);
	return WINPR_CXX_COMPAT_CAST(INT64, d);
}

UINT64 WINPR_JSON_GetUIntegerValue(const WINPR_JSON* item)
{
	const double d = WINPR_JSON_GetNumberValue(item);
	return WINPR_CXX_COMPAT_CAST(UINT64, d);
}

BOOL WINPR_JSON_IsInvalid(const WINPR_JSON* item)
{
	return cJSON_IsInvalid((const cJSON*)item);
}

BOOL WINPR_JSON_IsFalse(const WINPR_JSON* item)
{
	return cJSON_IsFalse((const cJSON*)item);
}

BOOL WINPR_JSON_IsTrue(const WINPR_JSON* item)
{
	return cJSON_IsTrue((const cJSON*)item);
}

BOOL WINPR_JSON_IsBool(const WINPR_JSON* item)
{
	return cJSON_IsBool((const cJSON*)item);
}

BOOL WINPR_JSON_IsNull(const WINPR_JSON* item)
{
	return cJSON_IsNull((const cJSON*)item);
}

BOOL WINPR_JSON_IsNumber(const WINPR_JSON* item)
{
	return cJSON_IsNumber((const cJSON*)item);
}

BOOL WINPR_JSON_IsString(const WINPR_JSON* item)
{
	return cJSON_IsString((const cJSON*)item);
}

BOOL WINPR_JSON_IsArray(const WINPR_JSON* item)
{
	return cJSON_IsArray((const cJSON*)item);
}

BOOL WINPR_JSON_IsObject(const WINPR_JSON* item)
{
	return cJSON_IsObject((const cJSON*)item);
}

WINPR_JSON* WINPR_JSON_CreateNull(void)
{
	return cJSON_CreateNull();
}

WINPR_JSON* WINPR_JSON_CreateTrue(void)
{
	return cJSON_CreateTrue();
}

WINPR_JSON* WINPR_JSON_CreateFalse(void)
{
	return cJSON_CreateFalse();
}

WINPR_JSON* WINPR_JSON_CreateBool(BOOL boolean)
{
	return cJSON_CreateBool(boolean);
}

WINPR_JSON* WINPR_JSON_CreateNumber(double num)
{
	return cJSON_CreateNumber(num);
}

WINPR_JSON* WINPR_JSON_CreateString(const char* string)
{
	return cJSON_CreateString(string);
}

WINPR_JSON* WINPR_JSON_CreateArray(void)
{
	return cJSON_CreateArray();
}

WINPR_JSON* WINPR_JSON_CreateObject(void)
{
	return cJSON_CreateObject();
}

WINPR_JSON* WINPR_JSON_AddNullToObject(WINPR_JSON* object, const char* name)
{
	return cJSON_AddNullToObject((cJSON*)object, name);
}

WINPR_JSON* WINPR_JSON_AddTrueToObject(WINPR_JSON* object, const char* name)
{
	return cJSON_AddTrueToObject((cJSON*)object, name);
}

WINPR_JSON* WINPR_JSON_AddFalseToObject(WINPR_JSON* object, const char* name)
{
	return cJSON_AddFalseToObject((cJSON*)object, name);
}

WINPR_JSON* WINPR_JSON_AddBoolToObject(WINPR_JSON* object, const char* name, BOOL boolean)
{
	return cJSON_AddBoolToObject((cJSON*)object, name, boolean);
}

WINPR_JSON* WINPR_JSON_AddNumberToObject(WINPR_JSON* object, const char* name, double number)
{
	return cJSON_AddNumberToObject((cJSON*)object, name, number);
}

WINPR_JSON* WINPR_JSON_AddIntegerToObject(WINPR_JSON* object, const char* name, int64_t number)
{
	char str[64] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(str, sizeof(str), "%" PRId64, number);
	return cJSON_AddRawToObject((cJSON*)object, name, str);
}

WINPR_JSON* WINPR_JSON_AddUIntegerToObject(WINPR_JSON* object, const char* name, uint64_t number)
{
	char str[64] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(str, sizeof(str), "%" PRIu64, number);
	return cJSON_AddRawToObject((cJSON*)object, name, str);
}

WINPR_JSON* WINPR_JSON_AddStringToObject(WINPR_JSON* object, const char* name, const char* string)
{
	return cJSON_AddStringToObject((cJSON*)object, name, string);
}

WINPR_JSON* WINPR_JSON_AddObjectToObject(WINPR_JSON* object, const char* name)
{
	return cJSON_AddObjectToObject((cJSON*)object, name);
}

BOOL WINPR_JSON_AddItemToArray(WINPR_JSON* array, WINPR_JSON* item)
{
#if defined(USE_CJSON_COMPAT)
	if ((array == nullptr) || (item == nullptr))
		return FALSE;
	cJSON_AddItemToArray((cJSON*)array, (cJSON*)item);
	return TRUE;
#else
	return cJSON_AddItemToArray((cJSON*)array, (cJSON*)item);
#endif
}

WINPR_JSON* WINPR_JSON_AddArrayToObject(WINPR_JSON* object, const char* name)
{
	return cJSON_AddArrayToObject((cJSON*)object, name);
}

WINPR_ATTR_MALLOC(free, 1)
static char* returnCopy(char* str)
{
	if (!str)
		return nullptr;
	char* copy = _strdup(str);
	cJSON_free(str);
	return copy;
}

char* WINPR_JSON_Print(WINPR_JSON* item)
{
	return returnCopy(cJSON_Print((const cJSON*)item));
}

char* WINPR_JSON_PrintUnformatted(WINPR_JSON* item)
{
	return returnCopy(cJSON_PrintUnformatted((const cJSON*)item));
}
