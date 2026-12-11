/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * [MS-TSGU] RDGUDP transport unit tests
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
#include <stdlib.h>
#include <string.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crt.h>
#include <winpr/crypto.h>
#include <winpr/error.h>
#include <winpr/stream.h>
#include <winpr/wlog.h>

#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <freerdp/crypto/certificate.h>
#include <freerdp/settings_types.h>

#include "../../crypto/certificate.h"
#include "../gateway/rdgudp.h"
#include "../rdpudp.h"

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			(void)fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #cond); \
			goto fail;                                                       \
		}                                                                    \
	} while (0)

#define SIM_MAX_DATAGRAMS 32
#define SIM_MAX_DATAGRAM_SIZE 4096

typedef struct
{
	BYTE data[SIM_MAX_DATAGRAM_SIZE];
	size_t length;
} SimDatagram;

typedef struct
{
	SimDatagram items[SIM_MAX_DATAGRAMS];
	size_t head;
	size_t count;
} SimQueue;

static BOOL queue_push(SimQueue* q, const BYTE* data, size_t length)
{
	if ((q->count >= SIM_MAX_DATAGRAMS) || (length > SIM_MAX_DATAGRAM_SIZE))
		return FALSE;
	const size_t idx = (q->head + q->count) % SIM_MAX_DATAGRAMS;
	memcpy(q->items[idx].data, data, length);
	q->items[idx].length = length;
	q->count++;
	return TRUE;
}

static BOOL queue_pop(SimQueue* q, BYTE* out, size_t* length)
{
	if (q->count == 0)
		return FALSE;
	memcpy(out, q->items[q->head].data, q->items[q->head].length);
	*length = q->items[q->head].length;
	q->head = (q->head + 1) % SIM_MAX_DATAGRAMS;
	q->count--;
	return TRUE;
}

typedef struct
{
	SSL_CTX* ctx;
	SSL* ssl;
	BIO_METHOD* bioMethod;
	BYTE wireIn[SIM_MAX_DATAGRAM_SIZE];
	size_t wireInLength;
	SimQueue c2s;
	SimQueue s2c;
	BOOL seenCorrelation;
	UINT32 correlationCount;
	BYTE correlationId[16];
	BOOL cookieExchange;
	BOOL sentHelloVerify;
	UINT64 nowMs;
	/* Reassembled CONNECT_PKT */
	BYTE connectBuf[8192];
	size_t connectLen;
	UINT16 expectedFragments;
	UINT16 receivedFragments;
	BOOL firstFragmentPadded;
	size_t firstFragmentWireLen;
	/* Received DATA_PKT payload */
	SimQueue appFromClient;
	/* Optional inner rdpUdp server */
	rdpUdp* serverUdp;
} SimDtlsGateway;

static int sim_bio_create(BIO* bio)
{
	BIO_set_init(bio, 1);
	BIO_set_data(bio, nullptr);
	return 1;
}

static int sim_bio_destroy(BIO* bio)
{
	if (!bio)
		return 0;
	BIO_set_init(bio, 0);
	BIO_set_data(bio, nullptr);
	return 1;
}

static int sim_bio_read(BIO* bio, char* buf, int size)
{
	BIO_clear_retry_flags(bio);
	SimDtlsGateway* gw = BIO_get_data(bio);
	if (!gw || (gw->wireInLength == 0))
	{
		BIO_set_retry_read(bio);
		return -1;
	}
	const size_t copy = MIN((size_t)size, gw->wireInLength);
	memcpy(buf, gw->wireIn, copy);
	gw->wireInLength = 0;
	return WINPR_ASSERTING_INT_CAST(int, copy);
}

static int sim_bio_write(BIO* bio, const char* buf, int size)
{
	BIO_clear_retry_flags(bio);
	SimDtlsGateway* gw = BIO_get_data(bio);
	if (!gw || (size <= 0))
		return -1;
	if (!queue_push(&gw->s2c, (const BYTE*)buf, (size_t)size))
		return -1;
	return size;
}

static long sim_bio_ctrl(BIO* bio, int cmd, long num, void* ptr)
{
	WINPR_UNUSED(bio);
	WINPR_UNUSED(ptr);
	switch (cmd)
	{
		case BIO_CTRL_FLUSH:
			return 1;
		case BIO_CTRL_DGRAM_QUERY_MTU:
		case BIO_CTRL_DGRAM_GET_MTU:
			return 1350;
		case BIO_CTRL_DGRAM_SET_MTU:
			return num;
		case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
			return 1200;
		case BIO_CTRL_DGRAM_MTU_EXCEEDED:
			return 0;
		default:
			return 0;
	}
}

static BOOL generate_self_signed_cert(X509** outCert, EVP_PKEY** outKey, BYTE** outPubKey,
                                      DWORD* outPubKeyLen)
{
	EVP_PKEY_CTX* pctx = nullptr;
	EVP_PKEY* pkey = nullptr;
	X509* x509 = nullptr;
	rdpCertificate* rdpCert = nullptr;
	BOOL ok = FALSE;

	pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
	if (!pctx || (EVP_PKEY_keygen_init(pctx) <= 0) ||
	    (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) <= 0) ||
	    (EVP_PKEY_keygen(pctx, &pkey) <= 0) || !pkey)
		goto fail;

	x509 = X509_new();
	if (!x509)
		goto fail;
	if ((X509_set_version(x509, 2) != 1) || (ASN1_INTEGER_set(X509_get_serialNumber(x509), 1) != 1))
		goto fail;
	if (!X509_gmtime_adj(X509_getm_notBefore(x509), -3600) ||
	    !X509_gmtime_adj(X509_getm_notAfter(x509), 86400))
		goto fail;
	if (X509_set_pubkey(x509, pkey) != 1)
		goto fail;

	X509_NAME* name = X509_NAME_new();
	if (!name)
		goto fail;
	const BOOL nameOk =
	    (X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"gw.test.local",
		                            -1, -1, 0) == 1) &&
	    (X509_set_subject_name(x509, name) == 1) && (X509_set_issuer_name(x509, name) == 1);
	X509_NAME_free(name);
	if (!nameOk)
		goto fail;

	if (X509_sign(x509, pkey, EVP_sha256()) <= 0)
		goto fail;

	rdpCert = freerdp_certificate_new_from_x509(x509, nullptr);
	if (!rdpCert || !freerdp_certificate_get_public_key(rdpCert, outPubKey, outPubKeyLen))
		goto fail;

	*outCert = x509;
	*outKey = pkey;
	x509 = nullptr;
	pkey = nullptr;
	ok = TRUE;
fail:
	freerdp_certificate_free(rdpCert);
	X509_free(x509);
	EVP_PKEY_free(pkey);
	EVP_PKEY_CTX_free(pctx);
	return ok;
}

static BOOL sim_gw_init_version(SimDtlsGateway* gw, X509* cert, EVP_PKEY* key, int minVer,
                                int maxVer)
{
	memset(gw, 0, sizeof(*gw));
	gw->nowMs = 1000;

	gw->ctx = SSL_CTX_new(DTLS_server_method());
	if (!gw->ctx)
		return FALSE;
#if (OPENSSL_VERSION_NUMBER >= 0x10100000L) && !defined(LIBRESSL_VERSION_NUMBER)
	if (minVer == DTLS1_VERSION)
		SSL_CTX_set_security_level(gw->ctx, 0);
#endif
	if (!SSL_CTX_set_min_proto_version(gw->ctx, minVer))
		return FALSE;
	if ((maxVer != 0) && !SSL_CTX_set_max_proto_version(gw->ctx, maxVer))
		return FALSE;
	if ((SSL_CTX_use_certificate(gw->ctx, cert) != 1) ||
	    (SSL_CTX_use_PrivateKey(gw->ctx, key) != 1))
		return FALSE;
	SSL_CTX_set_options(gw->ctx, SSL_OP_NO_QUERY_MTU);

	gw->bioMethod = BIO_meth_new(BIO_TYPE_DGRAM | BIO_TYPE_SOURCE_SINK, "SimRdgUdp");
	if (!gw->bioMethod)
		return FALSE;
	BIO_meth_set_create(gw->bioMethod, sim_bio_create);
	BIO_meth_set_destroy(gw->bioMethod, sim_bio_destroy);
	BIO_meth_set_read(gw->bioMethod, sim_bio_read);
	BIO_meth_set_write(gw->bioMethod, sim_bio_write);
	BIO_meth_set_ctrl(gw->bioMethod, sim_bio_ctrl);

	BIO* bio = BIO_new(gw->bioMethod);
	if (!bio)
		return FALSE;
	BIO_set_data(bio, gw);

	gw->ssl = SSL_new(gw->ctx);
	if (!gw->ssl)
	{
		BIO_free(bio);
		return FALSE;
	}
	SSL_set_bio(gw->ssl, bio, bio);
	SSL_set_accept_state(gw->ssl);
	SSL_set_options(gw->ssl, SSL_OP_NO_QUERY_MTU);
	(void)SSL_set_mtu(gw->ssl, 1350);
	return TRUE;
}

static BOOL sim_gw_init(SimDtlsGateway* gw, X509* cert, EVP_PKEY* key)
{
	return sim_gw_init_version(gw, cert, key, DTLS1_2_VERSION, 0);
}

static void sim_gw_cleanup(SimDtlsGateway* gw)
{
	SSL_free(gw->ssl);
	SSL_CTX_free(gw->ctx);
	BIO_meth_free(gw->bioMethod);
	memset(gw, 0, sizeof(*gw));
}

static BOOL sim_client_wire_send(void* custom, const BYTE* data, size_t length)
{
	SimDtlsGateway* gw = custom;
	return queue_push(&gw->c2s, data, length);
}

static UINT64 sim_clock_ms(void* custom)
{
	const SimDtlsGateway* gw = custom;
	return gw->nowMs;
}

/* Strips [MS-TSGU] 2.2.11.9 UDP_CORRELATION_INFO trailer from ClientHello if present. */
static size_t sim_gw_strip_correlation(SimDtlsGateway* gw, const BYTE* data, size_t length)
{
	if (length <= 26)
		return length;

	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuf, &data[length - 26], 26);
	if (!s)
		return length;

	const UINT32 reserved = Stream_Get_UINT32(s);
	const UINT16 sig1 = Stream_Get_UINT16(s);
	const BYTE* corr = Stream_ConstPointer(s);
	Stream_Seek(s, 16);
	const UINT16 sig2 = Stream_Get_UINT16(s);
	const UINT16 cbStruct = Stream_Get_UINT16(s);

	if ((reserved == 0) && (sig1 == 0x1DAA) && (sig2 == 0xAA1D) && (cbStruct == 26))
	{
		gw->seenCorrelation = TRUE;
		gw->correlationCount++;
		memcpy(gw->correlationId, corr, 16);
		return length - 26;
	}
	return length;
}

static int sim_cookie_generate(SSL* ssl, unsigned char* cookie, unsigned int* cookie_len)
{
	WINPR_UNUSED(ssl);
	memset(cookie, 0x42, 32);
	*cookie_len = 32;
	return 1;
}

static int sim_cookie_verify(SSL* ssl, const unsigned char* cookie, unsigned int cookie_len)
{
	WINPR_UNUSED(ssl);
	if (cookie_len != 32)
		return 0;
	for (unsigned int i = 0; i < 32; i++)
	{
		if (cookie[i] != 0x42)
			return 0;
	}
	return 1;
}

static BOOL sim_gw_step_server(SimDtlsGateway* gw)
{
	BYTE raw[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
	size_t rawLen = 0;

	while (queue_pop(&gw->c2s, raw, &rawLen))
	{
		/* Simulate Windows RD Gateway: strip UDP_CORRELATION_INFO only on initial ClientHello
		 * (before HelloVerifyRequest). Any trailing bytes on ClientHello #2 are left intact so
		 * OpenSSL rejects them just like Schannel does. */
		const size_t dtlsLen =
		    gw->sentHelloVerify ? rawLen : sim_gw_strip_correlation(gw, raw, rawLen);
		memcpy(gw->wireIn, raw, dtlsLen);
		gw->wireInLength = dtlsLen;

		if (!SSL_is_init_finished(gw->ssl))
		{
			const size_t beforeS2c = gw->s2c.count;
			const int rc = SSL_do_handshake(gw->ssl);
			gw->wireInLength = 0;
			if (gw->cookieExchange && !gw->sentHelloVerify && (gw->s2c.count > beforeS2c))
				gw->sentHelloVerify = TRUE;
			if (rc != 1)
			{
				const int err = SSL_get_error(gw->ssl, rc);
				if ((err != SSL_ERROR_WANT_READ) && (err != SSL_ERROR_WANT_WRITE))
					return FALSE;
			}
			continue;
		}

		BYTE plain[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
		const int rc = SSL_read(gw->ssl, plain, WINPR_ASSERTING_INT_CAST(int, sizeof(plain)));
		gw->wireInLength = 0;
		if (rc <= 0)
		{
			const int err = SSL_get_error(gw->ssl, rc);
			if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
				continue;
			return FALSE;
		}

		const size_t plainLen = WINPR_ASSERTING_INT_CAST(size_t, rc);
		if (plainLen < 4)
			return FALSE;
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, plain, plainLen);
		const UINT16 pktId = Stream_Get_UINT16(s);
		const UINT16 pktLen = Stream_Get_UINT16(s);
		if (4u + pktLen > plainLen)
			return FALSE;

		if (pktId == 5) /* PKT_TYPE_CONNECT_REQ_FRAGMENT */
		{
			if (pktLen < 6)
				return FALSE;
			const UINT16 fragId = Stream_Get_UINT16(s);
			const UINT16 numFrags = Stream_Get_UINT16(s);
			const UINT16 fragLen = Stream_Get_UINT16(s);
			if (6u + fragLen > pktLen)
				return FALSE;
			if (fragId == 0)
			{
				gw->connectLen = 0;
				gw->receivedFragments = 0;
				gw->expectedFragments = numFrags;
				gw->firstFragmentWireLen = plainLen;
				gw->firstFragmentPadded = (plainLen > 4u + pktLen);
			}
			if (gw->connectLen + fragLen > sizeof(gw->connectBuf))
				return FALSE;
			memcpy(&gw->connectBuf[gw->connectLen], Stream_ConstPointer(s), fragLen);
			gw->connectLen += fragLen;
			gw->receivedFragments++;
		}
		else if (pktId == 3) /* PKT_TYPE_PAYLOAD */
		{
			if (!queue_push(&gw->appFromClient, &plain[4], pktLen))
				return FALSE;
		}
	}
	return TRUE;
}

static BOOL sim_pump(SimDtlsGateway* gw, rdpRdgUdp* client)
{
	for (int round = 0; round < 20; round++)
	{
		BOOL progressed = FALSE;
		if (gw->c2s.count > 0)
		{
			if (!sim_gw_step_server(gw))
				return FALSE;
			progressed = TRUE;
		}
		BYTE raw[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
		size_t rawLen = 0;
		while (queue_pop(&gw->s2c, raw, &rawLen))
		{
			if (!rdgudp_receive_wire(client, raw, rawLen))
				return FALSE;
			progressed = TRUE;
		}
		if (!progressed)
			break;
	}
	return TRUE;
}

static BOOL sim_gw_send_connect_resp_isn(SimDtlsGateway* gw, UINT32 hr, UINT16 upMtu,
                                         UINT16 downMtu, INT32 recvIsn, BOOL eightByteResult)
{
	const UINT16 bodyLen = eightByteResult ? 16u : 12u;
	BYTE pkt[20] = WINPR_C_ARRAY_INIT;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, pkt, 4u + bodyLen);
	if (!s)
		return FALSE;

	Stream_Write_UINT16(s, 2);       /* PKT_TYPE_CONNECT_RESP */
	Stream_Write_UINT16(s, bodyLen); /* pktLen */
	Stream_Write_UINT16(s, upMtu);
	Stream_Write_UINT16(s, downMtu);
	Stream_Write_INT32(s, recvIsn);
	Stream_Write_UINT32(s, hr);
	if (eightByteResult)
		Stream_Write_UINT32(s, 0);

	return SSL_write(gw->ssl, pkt, (int)(4u + bodyLen)) == (int)(4u + bodyLen);
}

static BOOL sim_gw_send_connect_resp(SimDtlsGateway* gw, UINT32 hr, UINT16 upMtu, UINT16 downMtu,
                                     BOOL eightByteResult)
{
	return sim_gw_send_connect_resp_isn(gw, hr, upMtu, downMtu, -1, eightByteResult);
}

static BOOL sim_gw_send_data(SimDtlsGateway* gw, const BYTE* data, size_t length)
{
	BYTE pkt[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
	if (4u + length > sizeof(pkt))
		return FALSE;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, pkt, 4u + length);
	Stream_Write_UINT16(s, 3); /* PKT_TYPE_PAYLOAD */
	Stream_Write_UINT16(s, (UINT16)length);
	Stream_Write(s, data, length);
	return SSL_write(gw->ssl, pkt, (int)(4u + length)) == (int)(4u + length);
}

static BOOL sim_gw_send_disconnect(SimDtlsGateway* gw, UINT32 reason)
{
	BYTE pkt[12] = WINPR_C_ARRAY_INIT;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, pkt, sizeof(pkt));
	Stream_Write_UINT16(s, 4); /* PKT_TYPE_DISCONNECT */
	Stream_Write_UINT16(s, 8);
	Stream_Write_UINT32(s, reason);
	Stream_Write_UINT32(s, 0);
	return SSL_write(gw->ssl, pkt, (int)sizeof(pkt)) == (int)sizeof(pkt);
}

typedef struct
{
	SimQueue received;
} ClientCapture;

static BOOL capture_receive(void* custom, BYTE* data, size_t length)
{
	ClientCapture* cap = custom;
	return queue_push(&cap->received, data, length);
}

static BOOL test_rdgudp_full_handshake_and_data(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));

	BYTE cookie[64] = WINPR_C_ARRAY_INIT;
	for (size_t i = 0; i < sizeof(cookie); i++)
		cookie[i] = (BYTE)(i ^ 0x5Au);

	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;
	info.hasCorrelationId = TRUE;
	for (size_t i = 0; i < 16; i++)
		info.correlationId[i] = (BYTE)(0xA0 + i);

	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	rdgudp_set_clock(client, sim_clock_ms, &gw);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_DTLS_HANDSHAKE);

	/* Complete DTLS handshake and let client send CONNECT_PKT_FRAGMENT */
	CHECK(sim_pump(&gw, client));
	CHECK(SSL_version(gw.ssl) == DTLS1_2_VERSION);
	CHECK(gw.seenCorrelation);
	CHECK(gw.correlationCount == 1);
	CHECK(memcmp(gw.correlationId, info.correlationId, 16) == 0);
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTING);
	CHECK(gw.expectedFragments == 1);
	CHECK(gw.receivedFragments == 1);
	CHECK(gw.firstFragmentPadded);
	CHECK(gw.firstFragmentWireLen == 1250);

	/* Verify reassembled CONNECT_PKT */
	CHECK(gw.connectLen == 20u + sizeof(cookie));
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, gw.connectBuf, gw.connectLen);
		CHECK(Stream_Get_UINT16(s) == 1); /* PKT_TYPE_CONNECT_REQ */
		CHECK(Stream_Get_UINT16(s) == 16u + sizeof(cookie));
		CHECK(Stream_Get_UINT16(s) == 3389);
		CHECK(Stream_Get_UINT16(s) == sizeof(cookie));
		CHECK(Stream_Get_UINT16(s) == 1350); /* uUpStreamMtu */
		CHECK(Stream_Get_UINT16(s) == 1350); /* uDownStreamMtu */
		CHECK(Stream_Get_UINT32(s) == 0);    /* fLossy = FALSE */
		CHECK(Stream_Get_INT32(s) == -1);    /* snSendISN = -1 */
		CHECK(memcmp(Stream_ConstPointer(s), cookie, sizeof(cookie)) == 0);
	}

	/* Server sends CONNECT_PKT_RESP (S_OK, 8-byte result per diagram) */
	CHECK(sim_gw_send_connect_resp(&gw, S_OK, 1386, 1386, TRUE));
	CHECK(sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTED);
	CHECK(rdgudp_get_max_payload(client) == 1286);

	/* Bidirectional DATA_PKT exchange */
	const BYTE msgOut[] = "hello-rdgudp-upstream";
	CHECK(rdgudp_send(client, msgOut, sizeof(msgOut)));
	CHECK(sim_pump(&gw, client));
	{
		BYTE buf[128] = WINPR_C_ARRAY_INIT;
		size_t len = 0;
		CHECK(queue_pop(&gw.appFromClient, buf, &len));
		CHECK(len == sizeof(msgOut));
		CHECK(memcmp(buf, msgOut, sizeof(msgOut)) == 0);
	}

	const BYTE msgIn[] = "hello-rdgudp-downstream";
	CHECK(sim_gw_send_data(&gw, msgIn, sizeof(msgIn)));
	CHECK(sim_pump(&gw, client));
	{
		BYTE buf[128] = WINPR_C_ARRAY_INIT;
		size_t len = 0;
		CHECK(queue_pop(&cap.received, buf, &len));
		CHECK(len == sizeof(msgIn));
		CHECK(memcmp(buf, msgIn, sizeof(msgIn)) == 0);
	}

	/* DISC_PKT transitions client to FAILED */
	CHECK(sim_gw_send_disconnect(&gw, 0x80070005));
	CHECK(!sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_FAILED);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

static BOOL test_rdgudp_fragmented_connect_and_retry(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));

	BYTE cookie[2500] = WINPR_C_ARRAY_INIT;
	for (size_t i = 0; i < sizeof(cookie); i++)
		cookie[i] = (BYTE)((i * 7u) & 0xFFu);

	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;

	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	rdgudp_set_clock(client, sim_clock_ms, &gw);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, client));

	/* 20 + 2500 = 2520 bytes -> 3 fragments (1000 + 1000 + 520) */
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTING);
	CHECK(gw.expectedFragments == 3);
	CHECK(gw.receivedFragments == 3);
	CHECK(gw.connectLen == 20u + sizeof(cookie));
	CHECK(memcmp(&gw.connectBuf[20], cookie, sizeof(cookie)) == 0);

	/* Simulate dropped response: advance clock past retry interval and verify retransmit */
	gw.receivedFragments = 0;
	gw.connectLen = 0;
	gw.nowMs += 1000;
	CHECK(rdgudp_check(client));
	CHECK(sim_pump(&gw, client));
	CHECK(gw.receivedFragments == 3);
	CHECK(gw.connectLen == 20u + sizeof(cookie));

	/* Server sends 4-byte HRESULT CONNECT_PKT_RESP */
	CHECK(sim_gw_send_connect_resp(&gw, S_OK, 1300, 1300, FALSE));
	CHECK(sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTED);
	CHECK(rdgudp_get_max_payload(client) == 1200);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

static BOOL test_rdgudp_cert_mismatch_rejected(wLog* log)
{
	BOOL rc = FALSE;
	X509* serverCert = nullptr;
	EVP_PKEY* serverKey = nullptr;
	BYTE* serverPubKey = nullptr;
	DWORD serverPubKeyLen = 0;
	X509* otherCert = nullptr;
	EVP_PKEY* otherKey = nullptr;
	BYTE* otherPubKey = nullptr;
	DWORD otherPubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&serverCert, &serverKey, &serverPubKey, &serverPubKeyLen));
	CHECK(generate_self_signed_cert(&otherCert, &otherKey, &otherPubKey, &otherPubKeyLen));
	CHECK(sim_gw_init(&gw, serverCert, serverKey));

	const BYTE cookie[16] = { 1, 2, 3, 4 };
	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = otherPubKey; /* Does not match serverCert */
	info.gatewayPublicKeyLength = otherPubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;

	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(!sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_FAILED);
	CHECK(gw.receivedFragments == 0);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(serverPubKey);
	free(otherPubKey);
	X509_free(serverCert);
	EVP_PKEY_free(serverKey);
	X509_free(otherCert);
	EVP_PKEY_free(otherKey);
	return rc;
}

static BOOL test_rdgudp_connect_rejected(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));

	const BYTE cookie[16] = { 9, 8, 7, 6 };
	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;

	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTING);

	CHECK(sim_gw_send_connect_resp(&gw, (UINT32)E_ACCESSDENIED, 1386, 1386, TRUE));
	CHECK(!sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_FAILED);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

typedef struct
{
	rdpRdgUdp* rdgudp;
	rdpUdp* clientUdp;
	SimDtlsGateway* gw;
	BYTE clientReceived[256];
	size_t clientReceivedLen;
	BYTE serverReceived[256];
	size_t serverReceivedLen;
} EndToEndBridge;

static BOOL bridge_client_rdpudp_send(void* custom, const BYTE* data, size_t length)
{
	EndToEndBridge* b = custom;
	return rdgudp_send(b->rdgudp, data, length);
}

static BOOL bridge_client_rdgudp_receive(void* custom, BYTE* data, size_t length)
{
	EndToEndBridge* b = custom;
	return rdpudp_receive(b->clientUdp, data, length);
}

static BOOL bridge_client_stream_receive(void* custom, const BYTE* data, size_t length)
{
	EndToEndBridge* b = custom;
	if (b->clientReceivedLen + length > sizeof(b->clientReceived))
		return FALSE;
	memcpy(&b->clientReceived[b->clientReceivedLen], data, length);
	b->clientReceivedLen += length;
	return TRUE;
}

static BOOL bridge_server_rdpudp_send(void* custom, const BYTE* data, size_t length)
{
	EndToEndBridge* b = custom;
	return sim_gw_send_data(b->gw, data, length);
}

static BOOL bridge_server_stream_receive(void* custom, const BYTE* data, size_t length)
{
	EndToEndBridge* b = custom;
	if (b->serverReceivedLen + length > sizeof(b->serverReceived))
		return FALSE;
	memcpy(&b->serverReceived[b->serverReceivedLen], data, length);
	b->serverReceivedLen += length;
	return TRUE;
}

/* Full stack: client rdpUdp (v3/RDPEUDP2) -> DATA_PKT -> DTLS -> SimGateway -> server rdpUdp */
static BOOL test_rdgudp_with_rdpudp_client(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	EndToEndBridge bridge = WINPR_C_ARRAY_INIT;
	rdpUdp* serverUdp = nullptr;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));
	bridge.gw = &gw;

	const BYTE cookie[32] = { 0x11, 0x22, 0x33, 0x44, 0x55 };
	BYTE cookieHash[32] = WINPR_C_ARRAY_INIT;
	for (size_t i = 0; i < sizeof(cookieHash); i++)
		cookieHash[i] = (BYTE)(i + 1);

	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;

	bridge.clientUdp = rdpudp_new(log, cookieHash, bridge_client_stream_receive, &bridge);
	serverUdp = rdpudp_new(log, nullptr, bridge_server_stream_receive, &bridge);
	CHECK(bridge.clientUdp && serverUdp);

	bridge.rdgudp = rdgudp_new(log, &info, bridge_client_rdgudp_receive, &bridge);
	CHECK(bridge.rdgudp != nullptr);
	CHECK(rdgudp_connect_custom(bridge.rdgudp, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, bridge.rdgudp));
	CHECK(sim_gw_send_connect_resp(&gw, S_OK, 1300, 1300, TRUE));
	CHECK(sim_pump(&gw, bridge.rdgudp));
	CHECK(rdgudp_get_state(bridge.rdgudp) == RDGUDP_STATE_CONNECTED);

	/* Start socketless client rdpUdp over RDGUDP (MTU capped by gateway path MTU = 1200) */
	CHECK(rdpudp_connect_custom(bridge.clientUdp, bridge_client_rdpudp_send, &bridge,
	                            rdgudp_get_max_payload(bridge.rdgudp)));

	/* Pump SYN -> gateway -> serverUdp -> SYN+ACK -> gateway -> clientUdp */
	for (int round = 0; round < 10; round++)
	{
		CHECK(sim_pump(&gw, bridge.rdgudp));
		BYTE inner[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
		size_t innerLen = 0;
		while (queue_pop(&gw.appFromClient, inner, &innerLen))
		{
			if (rdpudp_get_state(serverUdp) == RDPUDP_STATE_CLOSED)
			{
				BYTE synHash[32] = WINPR_C_ARRAY_INIT;
				CHECK(rdpudp_get_syn_cookie_hash(inner, innerLen, synHash));
				CHECK(memcmp(synHash, cookieHash, 32) == 0);
				CHECK(
				    rdpudp_accept(serverUdp, bridge_server_rdpudp_send, &bridge, inner, innerLen));
			}
			else
				CHECK(rdpudp_receive(serverUdp, inner, innerLen));
		}
		if ((rdpudp_get_state(bridge.clientUdp) == RDPUDP_STATE_ESTABLISHED) &&
		    (rdpudp_get_state(serverUdp) == RDPUDP_STATE_ESTABLISHED))
			break;
	}

	CHECK(rdpudp_get_state(bridge.clientUdp) == RDPUDP_STATE_ESTABLISHED);
	CHECK(rdpudp_get_state(serverUdp) == RDPUDP_STATE_ESTABLISHED);
	CHECK(rdpudp_get_version(bridge.clientUdp) == RDPUDP_PROTOCOL_VERSION_3);

	/* Exchange reliable stream data both ways through DTLS + DATA_PKT + RDP-UDP2 */
	const BYTE c2sPayload[] = "client-to-target-via-rdgudp";
	const BYTE s2cPayload[] = "target-to-client-via-rdgudp";
	CHECK(rdpudp_send(bridge.clientUdp, c2sPayload, sizeof(c2sPayload)));
	CHECK(rdpudp_send(serverUdp, s2cPayload, sizeof(s2cPayload)));

	for (int round = 0; round < 10; round++)
	{
		CHECK(sim_pump(&gw, bridge.rdgudp));
		BYTE inner[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
		size_t innerLen = 0;
		while (queue_pop(&gw.appFromClient, inner, &innerLen))
			CHECK(rdpudp_receive(serverUdp, inner, innerLen));
		if ((bridge.clientReceivedLen == sizeof(s2cPayload)) &&
		    (bridge.serverReceivedLen == sizeof(c2sPayload)))
			break;
	}

	CHECK(bridge.serverReceivedLen == sizeof(c2sPayload));
	CHECK(memcmp(bridge.serverReceived, c2sPayload, sizeof(c2sPayload)) == 0);
	CHECK(bridge.clientReceivedLen == sizeof(s2cPayload));
	CHECK(memcmp(bridge.clientReceived, s2cPayload, sizeof(s2cPayload)) == 0);

	rc = TRUE;
fail:
	rdpudp_free(bridge.clientUdp);
	rdpudp_free(serverUdp);
	rdgudp_free(bridge.rdgudp);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

static BOOL test_rdgudp_dtls10_fallback(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init_version(&gw, cert, key, DTLS1_VERSION, DTLS1_VERSION));

	const BYTE cookie[] = "dtls10-cookie";
	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);

	/* Default security level (2) must not negotiate DTLS 1.0 */
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;
	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	rdgudp_set_clock(client, sim_clock_ms, &gw);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(!sim_pump(&gw, client));
	rdgudp_free(client);
	client = nullptr;
	sim_gw_cleanup(&gw);

	/* Explicit tlsSecLevel == 0 (/tls:seclevel:0) permits DTLS 1.0 fallback */
	CHECK(sim_gw_init_version(&gw, cert, key, DTLS1_VERSION, DTLS1_VERSION));
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_0;
	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	rdgudp_set_clock(client, sim_clock_ms, &gw);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, client));
	CHECK(SSL_version(gw.ssl) == DTLS1_VERSION);
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTING);

	CHECK(sim_gw_send_connect_resp(&gw, S_OK, 1350, 1350, TRUE));
	CHECK(sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTED);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

static BOOL test_rdgudp_hello_verify_request_correlation(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	rdpRdgUdp* client = nullptr;
	ClientCapture cap = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));
	SSL_CTX_set_cookie_generate_cb(gw.ctx, sim_cookie_generate);
	SSL_CTX_set_cookie_verify_cb(gw.ctx, sim_cookie_verify);
	SSL_set_options(gw.ssl, SSL_OP_COOKIE_EXCHANGE);
	gw.cookieExchange = TRUE;

	const BYTE cookie[] = "hvr-cookie";
	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;
	info.hasCorrelationId = TRUE;
	for (size_t i = 0; i < 16; i++)
		info.correlationId[i] = (BYTE)(0xB0 + i);

	client = rdgudp_new(log, &info, capture_receive, &cap);
	CHECK(client != nullptr);
	rdgudp_set_clock(client, sim_clock_ms, &gw);
	CHECK(rdgudp_connect_custom(client, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, client));
	CHECK(gw.sentHelloVerify);
	CHECK(gw.seenCorrelation);
	CHECK(gw.correlationCount == 1);
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTING);

	CHECK(sim_gw_send_connect_resp(&gw, S_OK, 1350, 1350, TRUE));
	CHECK(sim_pump(&gw, client));
	CHECK(rdgudp_get_state(client) == RDGUDP_STATE_CONNECTED);

	rc = TRUE;
fail:
	rdgudp_free(client);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

static BOOL test_rdgudp_gateway_proxy_isn(wLog* log)
{
	BOOL rc = FALSE;
	X509* cert = nullptr;
	EVP_PKEY* key = nullptr;
	BYTE* pubKey = nullptr;
	DWORD pubKeyLen = 0;
	SimDtlsGateway gw = WINPR_C_ARRAY_INIT;
	EndToEndBridge bridge = WINPR_C_ARRAY_INIT;

	CHECK(generate_self_signed_cert(&cert, &key, &pubKey, &pubKeyLen));
	CHECK(sim_gw_init(&gw, cert, key));

	const BYTE cookie[] = "proxy-isn-cookie";
	rdpGatewayUdpInfo info = WINPR_C_ARRAY_INIT;
	info.udpPort = 3391;
	info.targetPort = 3389;
	info.gatewayHostname = "gw.test.local";
	info.gatewayPublicKey = pubKey;
	info.gatewayPublicKeyLength = pubKeyLen;
	info.authnCookie = cookie;
	info.authnCookieLength = sizeof(cookie);
	info.tlsSecLevel = FREERDP_TLS_SECLEVEL_112BIT;

	bridge.gw = &gw;
	bridge.clientUdp = rdpudp_new(log, nullptr, bridge_client_stream_receive, &bridge);
	CHECK(bridge.clientUdp != nullptr);
	const UINT32 sendIsn = rdpudp_get_initial_sequence(bridge.clientUdp);
	CHECK(sendIsn != UINT32_MAX);

	bridge.rdgudp = rdgudp_new(log, &info, bridge_client_rdgudp_receive, &bridge);
	CHECK(bridge.rdgudp != nullptr);
	rdgudp_set_clock(bridge.rdgudp, sim_clock_ms, &gw);
	rdgudp_set_send_isn(bridge.rdgudp, (INT32)sendIsn);
	CHECK(rdgudp_connect_custom(bridge.rdgudp, sim_client_wire_send, &gw));
	CHECK(sim_pump(&gw, bridge.rdgudp));
	CHECK(rdgudp_get_state(bridge.rdgudp) == RDGUDP_STATE_CONNECTING);

	/* Verify CONNECT_PKT carried our sendIsn */
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, gw.connectBuf, gw.connectLen);
		Stream_Seek(s, 4u + 2u + 2u + 2u + 2u + 4u);
		CHECK((UINT32)Stream_Get_INT32(s) == sendIsn);
	}

	/* Gateway completes SYN/SYN+ACK with target and returns snRecvISN = 0x12345678, MTU = 1232 */
	const UINT32 serverIsn = 0x12345678u;
	CHECK(sim_gw_send_connect_resp_isn(&gw, S_OK, 1232, 1232, (INT32)serverIsn, FALSE));
	CHECK(sim_pump(&gw, bridge.rdgudp));
	CHECK(rdgudp_get_state(bridge.rdgudp) == RDGUDP_STATE_CONNECTED);

	UINT32 gotRecvIsn = 0;
	CHECK(rdgudp_get_recv_isn(bridge.rdgudp, &gotRecvIsn));
	CHECK(gotRecvIsn == serverIsn);
	CHECK(rdgudp_get_max_payload(bridge.rdgudp) == 1132);

	/* Attach rdpUdp directly in ESTABLISHED v1 state and verify ACK + DATA packet format */
	CHECK(rdpudp_attach_established(bridge.clientUdp, bridge_client_rdpudp_send, &bridge,
	                                gotRecvIsn, rdgudp_get_max_payload(bridge.rdgudp)));
	CHECK(rdpudp_get_state(bridge.clientUdp) == RDPUDP_STATE_ESTABLISHED);
	CHECK(rdpudp_get_version(bridge.clientUdp) == RDPUDP_PROTOCOL_VERSION_1);

	const BYTE payload[] = "hello-tls-client-hello";
	CHECK(rdpudp_send(bridge.clientUdp, payload, sizeof(payload)));
	CHECK(sim_pump(&gw, bridge.rdgudp));

	/* First packet is standalone ACK, second is ACK|DATA acknowledging serverIsn */
	BYTE pkt[SIM_MAX_DATAGRAM_SIZE] = WINPR_C_ARRAY_INIT;
	size_t pktLen = 0;
	CHECK(queue_pop(&gw.appFromClient, pkt, &pktLen));
	CHECK(pktLen >= 12);
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, pkt, pktLen);
		CHECK(Stream_Get_UINT32_BE(s) == serverIsn); /* snSourceAck */
	}
	CHECK(queue_pop(&gw.appFromClient, pkt, &pktLen));
	CHECK(pktLen >= 20 + sizeof(payload));
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, pkt, pktLen);
		CHECK(Stream_Get_UINT32_BE(s) == serverIsn); /* snSourceAck */
		(void)Stream_Get_UINT16_BE(s);
		const UINT16 flags = Stream_Get_UINT16_BE(s);
		CHECK((flags & (0x0004u | 0x0008u)) == (0x0004u | 0x0008u)); /* ACK | DATA */
	}

	rc = TRUE;
fail:
	rdpudp_free(bridge.clientUdp);
	rdgudp_free(bridge.rdgudp);
	sim_gw_cleanup(&gw);
	free(pubKey);
	X509_free(cert);
	EVP_PKEY_free(key);
	return rc;
}

int TestRdgUdp(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	wLog* log = WLog_Get("test.rdgudp");
	if (!test_rdgudp_full_handshake_and_data(log))
		return 1;
	if (!test_rdgudp_fragmented_connect_and_retry(log))
		return 1;
	if (!test_rdgudp_cert_mismatch_rejected(log))
		return 1;
	if (!test_rdgudp_connect_rejected(log))
		return 1;
	if (!test_rdgudp_with_rdpudp_client(log))
		return 1;
	if (!test_rdgudp_dtls10_fallback(log))
		return 1;
	if (!test_rdgudp_hello_verify_request_correlation(log))
		return 1;
	if (!test_rdgudp_gateway_proxy_isn(log))
		return 1;
	return 0;
}
