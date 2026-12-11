/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Remote Desktop Gateway UDP transport ([MS-TSGU] RDGUDP)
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

#include <freerdp/config.h>

#include <string.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crt.h>
#include <winpr/error.h>
#include <winpr/stream.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>

#if !defined(_WIN32)
#include <netdb.h>
#include <sys/socket.h>
#endif

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <freerdp/crypto/certificate.h>

#include "../../crypto/certificate.h"
#include "../rdpudp.h"
#include "rdgudp.h"

/* [MS-TSGU] 2.2.5.4.1 UdpPktType */
typedef enum
{
	RDGUDP_PKT_CONNECT_REQ = 1,
	RDGUDP_PKT_CONNECT_RESP = 2,
	RDGUDP_PKT_PAYLOAD = 3,
	RDGUDP_PKT_DISCONNECT = 4,
	RDGUDP_PKT_CONNECT_REQ_FRAGMENT = 5
} RDGUDP_PKT_TYPE;

/* [MS-TSGU] 2.2.11.7 UDP_PACKET_HEADER */
#define RDGUDP_HEADER_LEN 4u

/* [MS-TSGU] 2.2.11.1 AASYNDATA & 2.2.11.2 AASYNDATARESP */
#define RDGUDP_AASYNDATA_LEN 12u
#define RDGUDP_AASYNDATARESP_LEN 8u

/* [MS-TSGU] 2.2.11.10 CONNECT_PKT_FRAGMENT fixed fields after UDP_PACKET_HEADER */
#define RDGUDP_FRAGMENT_HDR_LEN 6u

/* [MS-TSGU] 3.8.3 constants */
#define RDGUDP_MAX_DTLS_HDR_TRLR 96u
#define RDGUDP_LAYER_2_OVERHEAD (RDGUDP_MAX_DTLS_HDR_TRLR + RDGUDP_HEADER_LEN)
#define RDGUDP_MAX_CONNECT_REQ_FRAGMENT_SIZE 1000u

/* [MS-TSGU] 2.2.11.9 UDP_CORRELATION_INFO */
#define RDGUDP_CORRELATION_SIG1 0x1DAAu
#define RDGUDP_CORRELATION_SIG2 0xAA1Du
#define RDGUDP_CORRELATION_INFO_LEN 26u

/* Initial path MTU offered in AASYNDATA: leaves headroom for IP/UDP + DTLS on 1400-1500 byte
 * paths while staying large enough for RDP-UDP (1132-1232 bytes) after overhead. */
#define RDGUDP_INITIAL_MTU 1350u
#define RDGUDP_MIN_DTLS_MTU 1200u
#define RDGUDP_MAX_DTLS_MTU 1450u

/* Maximum wire datagram and decrypted plaintext buffer sizes. */
#define RDGUDP_MAX_DATAGRAM 4096u
#define RDGUDP_RECEIVE_BUFFER (2 * 1024 * 1024)
#define RDGUDP_INPUT_BUDGET 256u

/* Reliable CONNECT_PKT_FRAGMENT retry schedule ([MS-TSGU] 3.8.2). */
#define RDGUDP_CONNECT_RETRY_MS 1000u
#define RDGUDP_CONNECT_MAX_ATTEMPTS 5u

struct rdp_rdg_udp
{
	wLog* log;
	RDGUDP_STATE state;

	/* Gateway parameters copied from rdpGatewayUdpInfo */
	struct sockaddr_storage address;
	size_t addressLength;
	UINT16 targetPort;
	char* hostname;
	BYTE* gatewayPublicKey;
	size_t gatewayPublicKeyLength;
	BYTE* authnCookie;
	size_t authnCookieLength;
	UINT32 tlsSecLevel;
	BOOL hasCorrelationId;
	BYTE correlationId[16];

	/* Inner datagram receiver callback ([MS-RDPEUDP]) */
	rdpRdgUdpReceiveFn receive;
	void* receiveCustom;

	/* Socket or socketless wire transport */
	SOCKET sockfd;
	BOOL ownsSocket;
	rdpRdgUdpWireSendFn wireSend;
	void* wireSendCustom;

	/* Clock override for tests */
	rdpRdgUdpClockFn clock;
	void* clockCustom;

	/* OpenSSL DTLS state */
	SSL_CTX* ctx;
	SSL* ssl;
	BIO_METHOD* bioMethod;

	/* Single-datagram staging buffer feeding bio_read() so UDP datagram boundaries are preserved */
	BYTE wireIn[RDGUDP_MAX_DATAGRAM];
	size_t wireInLength;

	/* Negotiated MTU & [MS-RDPEUDP] ISN parameters */
	UINT16 dtlsMtu;
	UINT16 maxPayload;
	INT32 sendIsn;
	INT32 recvIsn;
	BOOL hasRecvIsn;
	UINT32 rxDataLogged;

	/* CONNECT_PKT_FRAGMENT retransmission state */
	UINT64 connectSentAt;
	UINT32 connectAttempts;
};

WINPR_ATTR_NODISCARD
static UINT64 rdgudp_now_ms(const rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);
	if (rdgudp->clock)
		return rdgudp->clock(rdgudp->clockCustom);
	return GetTickCount64();
}

static void rdgudp_log_ssl_errors(const rdpRdgUdp* rdgudp, const char* what)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(what);

	unsigned long err = 0;
	while ((err = ERR_get_error()) != 0)
	{
		char buffer[256] = WINPR_C_ARRAY_INIT;
		ERR_error_string_n(err, buffer, sizeof(buffer));
		WLog_Print(rdgudp->log, WLOG_WARN, "RDGUDP %s: %s", what, buffer);
	}
}

static void rdgudp_fail(rdpRdgUdp* rdgudp, const char* why)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(why);

	if (rdgudp->state == RDGUDP_STATE_FAILED)
		return;
	rdgudp->state = RDGUDP_STATE_FAILED;
	WLog_Print(rdgudp->log, WLOG_WARN, "RDGUDP tunnel failed: %s", why);
}

WINPR_ATTR_NODISCARD
static BOOL rdgudp_set_non_blocking(SOCKET sockfd)
{
	u_long arg = 1;
	return _ioctlsocket(sockfd, FIONBIO, &arg) == 0;
}

WINPR_ATTR_NODISCARD
static BOOL rdgudp_send_wire(rdpRdgUdp* rdgudp, const BYTE* data, size_t length)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(data || (length == 0));

	if (rdgudp->wireSend)
		return rdgudp->wireSend(rdgudp->wireSendCustom, data, length);

	if (rdgudp->sockfd == INVALID_SOCKET)
		return FALSE;

	const int rc =
	    _send(rdgudp->sockfd, (const char*)data, WINPR_ASSERTING_INT_CAST(int, length), 0);
	if (rc < 0)
	{
		const int error = WSAGetLastError();
		if (!rdpudp_socket_error_is_transient(error))
		{
			WLog_Print(rdgudp->log, WLOG_ERROR, "RDGUDP send failed with %d", error);
			return FALSE;
		}
		WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP transient send error %d", error);
	}
	return TRUE;
}

/* DTLS record header (13 bytes): ContentType(1)=0x16 (Handshake), Version(2)=0xFEFF/0xFEFD,
 * Epoch(2)=0x0000, Sequence(6), Length(2), followed by DTLS Handshake header (12 bytes):
 * HandshakeType(1)=0x01 (ClientHello), Length(3), MessageSeq(2), FragmentOffset(3),
 * FragmentLength(3).
 * Per [MS-TSGU] 2.2.11.9, UDP_CORRELATION_INFO is appended ONLY to the initial ClientHello
 * (MessageSeq == 0, before HelloVerifyRequest). Appending it to the post-cookie ClientHello
 * (MessageSeq == 1) leaves trailing bytes after the DTLS record that Windows Schannel discards. */
WINPR_ATTR_NODISCARD
static BOOL rdgudp_is_initial_dtls_client_hello(const BYTE* data, size_t length)
{
	if (!data || (length < 25))
		return FALSE;
	return (data[0] == 0x16) && (data[1] == 0xFE) && ((data[2] == 0xFF) || (data[2] == 0xFD)) &&
	       (data[3] == 0x00) && (data[4] == 0x00) && (data[13] == 0x01) && (data[17] == 0x00) &&
	       (data[18] == 0x00);
}

/* [MS-TSGU] 2.2.11.9 UDP_CORRELATION_INFO (26 bytes, little-endian). */
static void rdgudp_write_correlation_info(const BYTE correlationId[16],
                                          BYTE out[RDGUDP_CORRELATION_INFO_LEN])
{
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, out, RDGUDP_CORRELATION_INFO_LEN);
	WINPR_ASSERT(s);

	Stream_Write_UINT32(s, 0);                           /* uReserved (4 bytes) */
	Stream_Write_UINT16(s, RDGUDP_CORRELATION_SIG1);     /* uSignature1 (2 bytes) */
	Stream_Write(s, correlationId, 16);                  /* uCorrelationId (16 bytes) */
	Stream_Write_UINT16(s, RDGUDP_CORRELATION_SIG2);     /* uSignature2 (2 bytes) */
	Stream_Write_UINT16(s, RDGUDP_CORRELATION_INFO_LEN); /* uCbStruct (2 bytes) */
}

static int rdgudp_bio_create(BIO* bio)
{
	BIO_set_init(bio, 1);
	BIO_set_data(bio, nullptr);
	return 1;
}

static int rdgudp_bio_destroy(BIO* bio)
{
	if (!bio)
		return 0;
	BIO_set_init(bio, 0);
	BIO_set_data(bio, nullptr);
	return 1;
}

static int rdgudp_bio_read(BIO* bio, char* buf, int size)
{
	if (!bio || !buf || (size <= 0))
		return 0;

	BIO_clear_retry_flags(bio);
	rdpRdgUdp* rdgudp = BIO_get_data(bio);
	if (!rdgudp || (rdgudp->wireInLength == 0))
	{
		BIO_set_retry_read(bio);
		return -1;
	}

	const size_t copy = MIN((size_t)size, rdgudp->wireInLength);
	memcpy(buf, rdgudp->wireIn, copy);
	rdgudp->wireInLength = 0;
	return WINPR_ASSERTING_INT_CAST(int, copy);
}

static void rdgudp_ssl_info_cb(const SSL* ssl, int where, int ret)
{
	const rdpRdgUdp* rdgudp = SSL_get_app_data(ssl);
	if (!rdgudp || (where < 0))
		return;

	const unsigned int flags = (unsigned int)where;
	if (flags & SSL_CB_ALERT)
	{
		const char* dir = (flags & SSL_CB_READ) ? "read" : "write";
		WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP DTLS alert (%s): %s / %s", dir,
		           SSL_alert_type_string_long(ret), SSL_alert_desc_string_long(ret));
	}
	else if ((flags & SSL_CB_EXIT) && (ret <= 0))
	{
		if (ret < 0)
		{
			const int err = SSL_get_error(ssl, ret);
			if ((err != SSL_ERROR_WANT_READ) && (err != SSL_ERROR_WANT_WRITE))
				WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP DTLS error in %s (ssl_err=%d)",
				           SSL_state_string_long(ssl), err);
		}
		else
			WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP DTLS failed in %s",
			           SSL_state_string_long(ssl));
	}
}

static int rdgudp_bio_write(BIO* bio, const char* buf, int size)
{
	if (!bio || !buf || (size <= 0))
		return 0;

	BIO_clear_retry_flags(bio);
	rdpRdgUdp* rdgudp = BIO_get_data(bio);
	if (!rdgudp)
		return -1;

	const size_t len = (size_t)size;
	const BYTE* raw = (const BYTE*)buf;

	/* [MS-TSGU] 2.2.11.9 & 3.8.2: append UDP_CORRELATION_INFO to initial DTLS ClientHello only. */
	if (rdgudp->hasCorrelationId && (rdgudp->state == RDGUDP_STATE_DTLS_HANDSHAKE) &&
	    rdgudp_is_initial_dtls_client_hello(raw, len) &&
	    (len + RDGUDP_CORRELATION_INFO_LEN <= RDGUDP_MAX_DATAGRAM))
	{
		BYTE combined[RDGUDP_MAX_DATAGRAM] = WINPR_C_ARRAY_INIT;
		memcpy(combined, raw, len);
		rdgudp_write_correlation_info(rdgudp->correlationId, &combined[len]);
		WLog_Print(rdgudp->log, WLOG_DEBUG,
		           "RDGUDP wire TX %" PRIuz " bytes (DTLS ClientHello %" PRIuz
		           "B + UDP_CORRELATION_INFO 26B)",
		           len + RDGUDP_CORRELATION_INFO_LEN, len);
		if (!rdgudp_send_wire(rdgudp, combined, len + RDGUDP_CORRELATION_INFO_LEN))
			return -1;
		return size;
	}

	if (rdgudp->state != RDGUDP_STATE_CONNECTED)
		WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP wire TX %" PRIuz " bytes (type=0x%02" PRIx8 ")",
		           len, (len > 0) ? raw[0] : 0);

	if (!rdgudp_send_wire(rdgudp, raw, len))
		return -1;
	return size;
}

static long rdgudp_bio_ctrl(BIO* bio, int cmd, long num, void* ptr)
{
	rdpRdgUdp* rdgudp = BIO_get_data(bio);
	switch (cmd)
	{
		case BIO_CTRL_FLUSH:
			return 1;
		case BIO_CTRL_PENDING:
			return rdgudp ? WINPR_ASSERTING_INT_CAST(long, rdgudp->wireInLength) : 0;
		case BIO_CTRL_WPENDING:
			return 0;
		case BIO_CTRL_DGRAM_QUERY_MTU:
		case BIO_CTRL_DGRAM_GET_MTU:
			return rdgudp ? (long)rdgudp->dtlsMtu : (long)RDGUDP_INITIAL_MTU;
		case BIO_CTRL_DGRAM_SET_MTU:
			if (rdgudp && (num > 0) && (num <= UINT16_MAX))
				rdgudp->dtlsMtu = (UINT16)num;
			return num;
		case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
			return (long)RDGUDP_MIN_DTLS_MTU;
		case BIO_CTRL_DGRAM_MTU_EXCEEDED:
			return 0;
		case BIO_CTRL_DGRAM_SET_NEXT_TIMEOUT:
			WINPR_UNUSED(ptr);
			return 1;
		case BIO_CTRL_DGRAM_GET_RECV_TIMER_EXP:
		case BIO_CTRL_DGRAM_GET_SEND_TIMER_EXP:
			return 0;
		default:
			return 0;
	}
}

/* The gateway's DTLS session must present the same certificate public key that was already
 * verified on the HTTPS main channel (rdg->tlsOut). */
WINPR_ATTR_NODISCARD
static BOOL rdgudp_verify_peer(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	X509* x509 = SSL_get_peer_certificate(rdgudp->ssl);
	if (!x509)
	{
		WLog_Print(rdgudp->log, WLOG_WARN, "RDGUDP DTLS session has no gateway certificate");
		return FALSE;
	}

	BOOL rc = FALSE;
	BYTE* key = nullptr;
	DWORD keyLength = 0;
	rdpCertificate* cert = freerdp_certificate_new_from_x509(x509, nullptr);
	if (cert && freerdp_certificate_get_public_key(cert, &key, &keyLength))
	{
		rc = (keyLength == rdgudp->gatewayPublicKeyLength) &&
		     (memcmp(key, rdgudp->gatewayPublicKey, keyLength) == 0);
	}
	if (!rc)
		WLog_Print(rdgudp->log, WLOG_WARN,
		           "RDGUDP DTLS certificate does not match the gateway HTTPS certificate");

	free(key);
	freerdp_certificate_free(cert);
	X509_free(x509);
	return rc;
}

/* Builds CONNECT_PKT ([MS-TSGU] 2.2.11.3) and transmits it split into CONNECT_PKT_FRAGMENT
 * packets ([MS-TSGU] 2.2.11.10 & 3.8.3). */
WINPR_ATTR_NODISCARD
static BOOL rdgudp_send_connect_fragments(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	if (rdgudp->authnCookieLength > (UINT16_MAX - 16u))
		return FALSE;

	const UINT16 cookieLen = (UINT16)rdgudp->authnCookieLength;
	const UINT16 connectBodyLen = (UINT16)(2u + 2u + RDGUDP_AASYNDATA_LEN + cookieLen);
	const size_t reqLen = RDGUDP_HEADER_LEN + connectBodyLen;

	wStream* req = Stream_New(nullptr, reqLen);
	if (!req)
		return FALSE;

	/* [MS-TSGU] 2.2.11.3 CONNECT_PKT */
	Stream_Write_UINT16(req, RDGUDP_PKT_CONNECT_REQ); /* hdr.pktID */
	Stream_Write_UINT16(req, connectBodyLen);         /* hdr.pktLen */
	Stream_Write_UINT16(req, rdgudp->targetPort);     /* usPortNumber */
	Stream_Write_UINT16(req, cookieLen);              /* cbAuthnCookieLen */

	/* [MS-TSGU] 2.2.11.1 AASYNDATA */
	Stream_Write_UINT16(req, RDGUDP_INITIAL_MTU); /* uUpStreamMtu */
	Stream_Write_UINT16(req, RDGUDP_INITIAL_MTU); /* uDownStreamMtu */
	Stream_Write_UINT32(req, 0);                  /* fLossy = FALSE (reliable UDP-R) */
	Stream_Write_INT32(req, rdgudp->sendIsn);     /* snSendISN ([MS-TSGU] 2.2.11.1) */

	Stream_Write(req, rdgudp->authnCookie, cookieLen);
	Stream_SealLength(req);

	const UINT16 fragmentCount =
	    WINPR_ASSERTING_INT_CAST(UINT16, (reqLen + RDGUDP_MAX_CONNECT_REQ_FRAGMENT_SIZE - 1u) /
		                                     RDGUDP_MAX_CONNECT_REQ_FRAGMENT_SIZE);
	const size_t maxUdpPacketSize = RDGUDP_INITIAL_MTU - RDGUDP_LAYER_2_OVERHEAD;
	const BYTE* reqData = Stream_ConstBuffer(req);

	BOOL ok = TRUE;
	size_t offset = 0;
	for (UINT16 fragId = 0; fragId < fragmentCount; fragId++)
	{
		const size_t remaining = reqLen - offset;
		const UINT16 fragLen = (UINT16)MIN(remaining, (size_t)RDGUDP_MAX_CONNECT_REQ_FRAGMENT_SIZE);
		const UINT16 pktLen = (UINT16)(RDGUDP_FRAGMENT_HDR_LEN + fragLen);
		size_t wireLen = RDGUDP_HEADER_LEN + pktLen;

		/* [MS-TSGU] 3.8.3: pad the first fragment to MaxUdpPacketSize for path MTU probing. */
		if ((fragId == 0) && (wireLen < maxUdpPacketSize))
			wireLen = maxUdpPacketSize;

		wStream* frag = Stream_New(nullptr, wireLen);
		if (!frag)
		{
			ok = FALSE;
			break;
		}

		/* [MS-TSGU] 2.2.11.10 CONNECT_PKT_FRAGMENT */
		Stream_Write_UINT16(frag, RDGUDP_PKT_CONNECT_REQ_FRAGMENT); /* hdr.pktID */
		Stream_Write_UINT16(frag, pktLen);                          /* hdr.pktLen */
		Stream_Write_UINT16(frag, fragId);                          /* usFragmentID */
		Stream_Write_UINT16(frag, fragmentCount);                   /* usNoOfFragments */
		Stream_Write_UINT16(frag, fragLen);                         /* cbFragmentLength */
		Stream_Write(frag, &reqData[offset], fragLen);
		if (Stream_GetPosition(frag) < wireLen)
			Stream_Zero(frag, wireLen - Stream_GetPosition(frag));

		ERR_clear_error();
		const int written =
		    SSL_write(rdgudp->ssl, Stream_Buffer(frag), WINPR_ASSERTING_INT_CAST(int, wireLen));
		Stream_Free(frag, TRUE);
		if (written != WINPR_ASSERTING_INT_CAST(int, wireLen))
		{
			rdgudp_log_ssl_errors(rdgudp, "SSL_write CONNECT_PKT_FRAGMENT");
			ok = FALSE;
			break;
		}
		offset += fragLen;
	}

	Stream_Free(req, TRUE);
	if (ok)
	{
		rdgudp->connectSentAt = rdgudp_now_ms(rdgudp);
		rdgudp->connectAttempts++;
		WLog_Print(rdgudp->log, WLOG_DEBUG,
		           "RDGUDP sent CONNECT_PKT (%" PRIuz " bytes in %" PRIu16
		           " fragment(s), attempt %" PRIu32 ")",
		           reqLen, fragmentCount, rdgudp->connectAttempts);
	}
	return ok;
}

/* [MS-TSGU] 2.2.11.4 CONNECT_PKT_RESP */
WINPR_ATTR_NODISCARD
static BOOL rdgudp_handle_connect_resp(rdpRdgUdp* rdgudp, const BYTE* body, size_t bodyLen)
{
	WINPR_ASSERT(rdgudp);

	if (rdgudp->state == RDGUDP_STATE_CONNECTED)
		return TRUE; /* Duplicate response to a retransmitted connect fragment */

	if (rdgudp->state != RDGUDP_STATE_CONNECTING)
	{
		rdgudp_fail(rdgudp, "unexpected CONNECT_PKT_RESP");
		return FALSE;
	}

	/* AASYNDATARESP (8 bytes) + result (4-byte HRESULT or 8-byte LONG per spec diagram). */
	if (bodyLen < RDGUDP_AASYNDATARESP_LEN + 4u)
	{
		rdgudp_fail(rdgudp, "short CONNECT_PKT_RESP");
		return FALSE;
	}

	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuf, body, bodyLen);
	if (!s)
		return FALSE;

	const UINT16 upMtu = Stream_Get_UINT16(s);
	const UINT16 downMtu = Stream_Get_UINT16(s);
	const INT32 snRecvIsn = Stream_Get_INT32(s);
	const UINT32 hr = Stream_Get_UINT32(s);

	WLog_Print(rdgudp->log, WLOG_DEBUG,
	           "RDGUDP CONNECT_PKT_RESP: hr=0x%08" PRIx32 ", upMtu=%" PRIu16 ", downMtu=%" PRIu16
	           ", snRecvISN=%" PRId32 ", bodyLen=%" PRIuz,
	           hr, upMtu, downMtu, snRecvIsn, bodyLen);

	if (FAILED((HRESULT)hr))
	{
		WLog_Print(rdgudp->log, WLOG_WARN,
		           "RDGUDP gateway rejected UDP channel with HRESULT 0x%08" PRIx32, hr);
		rdgudp_fail(rdgudp, "gateway rejected CONNECT_PKT");
		return FALSE;
	}

	/* [MS-TSGU] 3.8.2: constrain DTLS fragments below min(uUpStreamMtu, uDownStreamMtu). */
	const UINT16 pathMtu = (upMtu > 0 && downMtu > 0) ? MIN(upMtu, downMtu) : RDGUDP_INITIAL_MTU;
	UINT16 dtlsMtu = pathMtu;
	if (dtlsMtu < RDGUDP_MIN_DTLS_MTU)
		dtlsMtu = RDGUDP_MIN_DTLS_MTU;
	if (dtlsMtu > RDGUDP_MAX_DTLS_MTU)
		dtlsMtu = RDGUDP_MAX_DTLS_MTU;
	rdgudp->dtlsMtu = dtlsMtu;
	(void)SSL_set_mtu(rdgudp->ssl, dtlsMtu);

	if (pathMtu > RDGUDP_LAYER_2_OVERHEAD)
	{
		const UINT16 inner = (UINT16)(pathMtu - RDGUDP_LAYER_2_OVERHEAD);
		rdgudp->maxPayload = (inner < 1132u) ? 1132u : inner;
	}
	else
		rdgudp->maxPayload = 1132u;

	rdgudp->recvIsn = snRecvIsn;
	rdgudp->hasRecvIsn = (snRecvIsn != -1);

	rdgudp->state = RDGUDP_STATE_CONNECTED;
	WLog_Print(rdgudp->log, WLOG_INFO,
	           "RDGUDP channel established (DTLS %s, %s, pathMtu=%" PRIu16 ", maxPayload=%" PRIu16
	           ")",
	           SSL_get_version(rdgudp->ssl), SSL_get_cipher_name(rdgudp->ssl), pathMtu,
	           rdgudp->maxPayload);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdgudp_process_plaintext(rdpRdgUdp* rdgudp, BYTE* buf, size_t length)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(buf);

	if (length < RDGUDP_HEADER_LEN)
	{
		WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP ignoring short packet (%" PRIuz " bytes)",
		           length);
		return TRUE;
	}

	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuf, buf, length);
	if (!s)
		return FALSE;

	const UINT16 pktId = Stream_Get_UINT16(s);
	const UINT16 pktLen = Stream_Get_UINT16(s);
	if (RDGUDP_HEADER_LEN + pktLen > length)
	{
		WLog_Print(rdgudp->log, WLOG_WARN,
		           "RDGUDP packet type %" PRIu16 " truncated (hdr pktLen=%" PRIu16 ", got %" PRIuz
		           ")",
		           pktId, pktLen, length - RDGUDP_HEADER_LEN);
		return TRUE;
	}

	BYTE* body = &buf[RDGUDP_HEADER_LEN];
	switch (pktId)
	{
		case RDGUDP_PKT_CONNECT_RESP:
			return rdgudp_handle_connect_resp(rdgudp, body, pktLen);

		case RDGUDP_PKT_PAYLOAD:
			if (rdgudp->state != RDGUDP_STATE_CONNECTED)
			{
				WLog_Print(rdgudp->log, WLOG_DEBUG,
				           "RDGUDP ignoring DATA_PKT before CONNECT_PKT_RESP");
				return TRUE;
			}
			if (pktLen == 0)
				return TRUE;
			if (rdgudp->rxDataLogged < 3)
			{
				rdgudp->rxDataLogged++;
				WLog_Print(rdgudp->log, WLOG_DEBUG,
				           "RDGUDP DATA_PKT RX #%" PRIu32 " (%" PRIu16
				           " bytes, hdr=%02x%02x%02x%02x %02x%02x%02x%02x)",
				           rdgudp->rxDataLogged, pktLen, (pktLen > 0) ? body[0] : 0,
				           (pktLen > 1) ? body[1] : 0, (pktLen > 2) ? body[2] : 0,
				           (pktLen > 3) ? body[3] : 0, (pktLen > 4) ? body[4] : 0,
				           (pktLen > 5) ? body[5] : 0, (pktLen > 6) ? body[6] : 0,
				           (pktLen > 7) ? body[7] : 0);
			}
			if (!rdgudp->receive(rdgudp->receiveCustom, body, pktLen))
			{
				rdgudp_fail(rdgudp, "inner RDP-UDP receiver failed");
				return FALSE;
			}
			return TRUE;

		case RDGUDP_PKT_DISCONNECT:
		{
			UINT32 reason = 0;
			if (pktLen >= 4u)
				Stream_Read_UINT32(s, reason);
			WLog_Print(rdgudp->log, WLOG_WARN,
			           "RDGUDP received DISC_PKT from gateway (reason=0x%08" PRIx32 ")", reason);
			rdgudp_fail(rdgudp, "gateway sent DISC_PKT");
			return FALSE;
		}

		default:
			WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP ignoring unexpected packet type %" PRIu16,
			           pktId);
			return TRUE;
	}
}

WINPR_ATTR_NODISCARD
static BOOL rdgudp_drive_dtls(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	if (rdgudp->state == RDGUDP_STATE_FAILED)
		return FALSE;

	if (rdgudp->state == RDGUDP_STATE_DTLS_HANDSHAKE)
	{
		ERR_clear_error();
		const int rc = SSL_do_handshake(rdgudp->ssl);
		if (rc != 1)
		{
			const int err = SSL_get_error(rdgudp->ssl, rc);
			if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
				return TRUE;
			rdgudp_log_ssl_errors(rdgudp, "DTLS handshake");
			rdgudp_fail(rdgudp, "DTLS handshake failed");
			return FALSE;
		}

		WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP DTLS handshake complete (%s, %s)",
		           SSL_get_version(rdgudp->ssl), SSL_get_cipher_name(rdgudp->ssl));

		if (!rdgudp_verify_peer(rdgudp))
		{
			rdgudp_fail(rdgudp, "gateway certificate mismatch");
			return FALSE;
		}

		rdgudp->state = RDGUDP_STATE_CONNECTING;
		if (!rdgudp_send_connect_fragments(rdgudp))
		{
			rdgudp_fail(rdgudp, "unable to send CONNECT_PKT");
			return FALSE;
		}
		return TRUE;
	}

	while ((rdgudp->state == RDGUDP_STATE_CONNECTING) || (rdgudp->state == RDGUDP_STATE_CONNECTED))
	{
		BYTE plain[RDGUDP_MAX_DATAGRAM] = WINPR_C_ARRAY_INIT;
		ERR_clear_error();
		const int rc = SSL_read(rdgudp->ssl, plain, WINPR_ASSERTING_INT_CAST(int, sizeof(plain)));
		if (rc > 0)
		{
			if (!rdgudp_process_plaintext(rdgudp, plain, WINPR_ASSERTING_INT_CAST(size_t, rc)))
				return FALSE;
			continue;
		}

		const int err = SSL_get_error(rdgudp->ssl, rc);
		if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
			break;
		rdgudp_log_ssl_errors(rdgudp, "DTLS read");
		rdgudp_fail(rdgudp, (err == SSL_ERROR_ZERO_RETURN) ? "gateway closed DTLS session"
		                                                   : "DTLS read error");
		return FALSE;
	}

	return rdgudp->state != RDGUDP_STATE_FAILED;
}

WINPR_ATTR_NODISCARD
static BOOL rdgudp_init_dtls(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	rdgudp->ctx = SSL_CTX_new(DTLS_client_method());
	if (!rdgudp->ctx)
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_new");
		return FALSE;
	}

	/* Windows Server RD Gateways speak DTLS 1.2 (or DTLS 1.0 on older/default configs, never
	 * DTLS 1.3). Default to DTLS 1.2 with modern ciphers and honor FreeRDP_TlsSecLevel; allow
	 * DTLS 1.0 + SHA-1 CBC fallback only when tlsSecLevel == 0 (/tls:seclevel:0). */
	const BOOL allowDtls10 = (rdgudp->tlsSecLevel == 0);
#if (OPENSSL_VERSION_NUMBER >= 0x10100000L) && !defined(LIBRESSL_VERSION_NUMBER)
	SSL_CTX_set_security_level(rdgudp->ctx,
	                           (rdgudp->tlsSecLevel > 5) ? 5 : (int)rdgudp->tlsSecLevel);
#endif
	if (!SSL_CTX_set_min_proto_version(rdgudp->ctx, allowDtls10 ? DTLS1_VERSION : DTLS1_2_VERSION))
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_set_min_proto_version");
		return FALSE;
	}
	if (!SSL_CTX_set_max_proto_version(rdgudp->ctx, DTLS1_2_VERSION))
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_set_max_proto_version");
		return FALSE;
	}

	SSL_CTX_set_options(rdgudp->ctx,
	                    SSL_OP_NO_TICKET | SSL_OP_NO_COMPRESSION | SSL_OP_NO_QUERY_MTU);
	/* The gateway certificate is pinned against the verified HTTPS certificate in
	 * rdgudp_verify_peer(). */
	SSL_CTX_set_verify(rdgudp->ctx, SSL_VERIFY_NONE, nullptr);

	const char* ciphers = allowDtls10 ? "ECDHE-RSA-AES256-GCM-SHA384:"
	                                    "ECDHE-RSA-AES128-GCM-SHA256:"
	                                    "ECDHE-ECDSA-AES256-GCM-SHA384:"
	                                    "ECDHE-ECDSA-AES128-GCM-SHA256:"
	                                    "ECDHE-RSA-AES256-SHA384:"
	                                    "ECDHE-RSA-AES128-SHA256:"
	                                    "AES256-GCM-SHA384:"
	                                    "AES128-GCM-SHA256:"
	                                    "AES256-SHA256:"
	                                    "AES128-SHA256:"
	                                    "ECDHE-RSA-AES256-SHA:"
	                                    "ECDHE-RSA-AES128-SHA:"
	                                    "ECDHE-ECDSA-AES256-SHA:"
	                                    "ECDHE-ECDSA-AES128-SHA:"
	                                    "AES256-SHA:"
	                                    "AES128-SHA"
	                                  : "ECDHE-RSA-AES256-GCM-SHA384:"
	                                    "ECDHE-RSA-AES128-GCM-SHA256:"
	                                    "ECDHE-ECDSA-AES256-GCM-SHA384:"
	                                    "ECDHE-ECDSA-AES128-GCM-SHA256:"
	                                    "ECDHE-RSA-AES256-SHA384:"
	                                    "ECDHE-RSA-AES128-SHA256:"
	                                    "AES256-GCM-SHA384:"
	                                    "AES128-GCM-SHA256:"
	                                    "AES256-SHA256:"
	                                    "AES128-SHA256";
	if (!SSL_CTX_set_cipher_list(rdgudp->ctx, ciphers))
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_set_cipher_list");
		return FALSE;
	}
	/* Keep the DTLS ClientHello compact enough for a single UDP datagram + UDP_CORRELATION_INFO. */
	if (!SSL_CTX_set1_groups_list(rdgudp->ctx, "X25519:P-256:P-384"))
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_set1_groups_list");
		return FALSE;
	}
	if (!SSL_CTX_set1_sigalgs_list(rdgudp->ctx, "rsa_pss_rsae_sha256:rsa_pss_rsae_sha384:"
	                                            "rsa_pkcs1_sha256:rsa_pkcs1_sha384:"
	                                            "ecdsa_secp256r1_sha256:ecdsa_secp384r1_sha384"))
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_CTX_set1_sigalgs_list");
		return FALSE;
	}
	SSL_CTX_set_read_ahead(rdgudp->ctx, 1);

	rdgudp->bioMethod = BIO_meth_new(BIO_TYPE_DGRAM | BIO_TYPE_SOURCE_SINK, "RDGUDP");
	if (!rdgudp->bioMethod)
		return FALSE;
	BIO_meth_set_create(rdgudp->bioMethod, rdgudp_bio_create);
	BIO_meth_set_destroy(rdgudp->bioMethod, rdgudp_bio_destroy);
	BIO_meth_set_read(rdgudp->bioMethod, rdgudp_bio_read);
	BIO_meth_set_write(rdgudp->bioMethod, rdgudp_bio_write);
	BIO_meth_set_ctrl(rdgudp->bioMethod, rdgudp_bio_ctrl);

	BIO* bio = BIO_new(rdgudp->bioMethod);
	if (!bio)
		return FALSE;
	BIO_set_data(bio, rdgudp);

	rdgudp->ssl = SSL_new(rdgudp->ctx);
	if (!rdgudp->ssl)
	{
		BIO_free(bio);
		return FALSE;
	}

	SSL_set_app_data(rdgudp->ssl, rdgudp);
	SSL_set_info_callback(rdgudp->ssl, rdgudp_ssl_info_cb);
	SSL_set_bio(rdgudp->ssl, bio, bio);
	SSL_set_connect_state(rdgudp->ssl);
	SSL_set_options(rdgudp->ssl, SSL_OP_NO_QUERY_MTU);
	(void)SSL_set_mtu(rdgudp->ssl, rdgudp->dtlsMtu);
	if (rdgudp->hostname)
		(void)SSL_set_tlsext_host_name(rdgudp->ssl, rdgudp->hostname);

	rdgudp->state = RDGUDP_STATE_DTLS_HANDSHAKE;
	return rdgudp_drive_dtls(rdgudp);
}

rdpRdgUdp* rdgudp_new(wLog* log, const rdpGatewayUdpInfo* info, rdpRdgUdpReceiveFn receive,
                      void* custom)
{
	WINPR_ASSERT(log);
	WINPR_ASSERT(info);
	WINPR_ASSERT(receive);

	if (!info->gatewayPublicKey || (info->gatewayPublicKeyLength == 0) || !info->authnCookie ||
	    (info->authnCookieLength == 0) || (info->authnCookieLength > UINT16_MAX - 16u))
		return nullptr;

	rdpRdgUdp* rdgudp = calloc(1, sizeof(rdpRdgUdp));
	if (!rdgudp)
		return nullptr;

	rdgudp->log = log;
	rdgudp->state = RDGUDP_STATE_INITIAL;
	rdgudp->sockfd = INVALID_SOCKET;
	rdgudp->receive = receive;
	rdgudp->receiveCustom = custom;
	rdgudp->address = info->address;
	rdgudp->addressLength = info->addressLength;
	rdgudp->targetPort = info->targetPort;
	rdgudp->dtlsMtu = RDGUDP_INITIAL_MTU;
	rdgudp->maxPayload = RDGUDP_INITIAL_MTU - RDGUDP_LAYER_2_OVERHEAD;
	rdgudp->sendIsn = -1;
	rdgudp->recvIsn = -1;
	rdgudp->tlsSecLevel = info->tlsSecLevel;
	rdgudp->hasCorrelationId = info->hasCorrelationId;
	if (info->hasCorrelationId)
		memcpy(rdgudp->correlationId, info->correlationId, sizeof(rdgudp->correlationId));

	if (info->gatewayHostname)
	{
		rdgudp->hostname = _strdup(info->gatewayHostname);
		if (!rdgudp->hostname)
			goto fail;
	}

	rdgudp->gatewayPublicKey = malloc(info->gatewayPublicKeyLength);
	if (!rdgudp->gatewayPublicKey)
		goto fail;
	memcpy(rdgudp->gatewayPublicKey, info->gatewayPublicKey, info->gatewayPublicKeyLength);
	rdgudp->gatewayPublicKeyLength = info->gatewayPublicKeyLength;

	rdgudp->authnCookie = malloc(info->authnCookieLength);
	if (!rdgudp->authnCookie)
		goto fail;
	memcpy(rdgudp->authnCookie, info->authnCookie, info->authnCookieLength);
	rdgudp->authnCookieLength = info->authnCookieLength;

	return rdgudp;
fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	rdgudp_free(rdgudp);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

BOOL rdgudp_connect(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	if ((rdgudp->state != RDGUDP_STATE_INITIAL) || (rdgudp->addressLength == 0))
		return FALSE;

	const struct sockaddr* addr = (const struct sockaddr*)&rdgudp->address;
	rdgudp->sockfd = _socket(addr->sa_family, SOCK_DGRAM, IPPROTO_UDP);
	if (rdgudp->sockfd == INVALID_SOCKET)
	{
		WLog_Print(rdgudp->log, WLOG_ERROR, "RDGUDP failed to create UDP socket");
		return FALSE;
	}
	rdgudp->ownsSocket = TRUE;

	const UINT32 optval = RDGUDP_RECEIVE_BUFFER;
	if (_setsockopt(rdgudp->sockfd, SOL_SOCKET, SO_RCVBUF, (const char*)&optval,
	                WINPR_ASSERTING_INT_CAST(int, sizeof(optval))) != 0)
		WLog_Print(rdgudp->log, WLOG_WARN, "RDGUDP setsockopt(SO_RCVBUF) failed");

	if (_connect(rdgudp->sockfd, addr, WINPR_ASSERTING_INT_CAST(int, rdgudp->addressLength)) != 0)
	{
		WLog_Print(rdgudp->log, WLOG_ERROR, "RDGUDP failed to connect UDP socket");
		return FALSE;
	}

	{
		char hostBuf[NI_MAXHOST] = WINPR_C_ARRAY_INIT;
		char servBuf[NI_MAXSERV] = WINPR_C_ARRAY_INIT;
		if (getnameinfo(addr, WINPR_ASSERTING_INT_CAST(socklen_t, rdgudp->addressLength), hostBuf,
		                sizeof(hostBuf), servBuf, sizeof(servBuf),
		                NI_NUMERICHOST | NI_NUMERICSERV) == 0)
			WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP UDP socket connected to %s:%s", hostBuf,
			           servBuf);
	}

	if (!rdgudp_set_non_blocking(rdgudp->sockfd))
		return FALSE;

	return rdgudp_init_dtls(rdgudp);
}

BOOL rdgudp_connect_custom(rdpRdgUdp* rdgudp, rdpRdgUdpWireSendFn wireSend, void* wireSendCustom)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(wireSend);

	if (rdgudp->state != RDGUDP_STATE_INITIAL)
		return FALSE;

	rdgudp->ownsSocket = FALSE;
	rdgudp->wireSend = wireSend;
	rdgudp->wireSendCustom = wireSendCustom;
	return rdgudp_init_dtls(rdgudp);
}

BOOL rdgudp_receive_wire(rdpRdgUdp* rdgudp, const BYTE* data, size_t length)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(data || (length == 0));

	if (rdgudp->state == RDGUDP_STATE_FAILED)
		return FALSE;
	if ((length == 0) || (length > sizeof(rdgudp->wireIn)))
		return TRUE;

	memcpy(rdgudp->wireIn, data, length);
	rdgudp->wireInLength = length;
	const BOOL rc = rdgudp_drive_dtls(rdgudp);
	rdgudp->wireInLength = 0;
	return rc;
}

BOOL rdgudp_check(rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	if ((rdgudp->state == RDGUDP_STATE_FAILED) || (rdgudp->state == RDGUDP_STATE_INITIAL))
		return FALSE;

	for (size_t count = 0; rdgudp->ownsSocket && (count < RDGUDP_INPUT_BUDGET); count++)
	{
		const int rc = _recv(rdgudp->sockfd, (char*)rdgudp->wireIn,
		                     WINPR_ASSERTING_INT_CAST(int, sizeof(rdgudp->wireIn)), 0);
		if (rc < 0)
		{
			const int error = WSAGetLastError();
			if (!rdpudp_socket_error_is_transient(error))
			{
				WLog_Print(rdgudp->log, WLOG_ERROR, "RDGUDP recv failed with %d", error);
				rdgudp_fail(rdgudp, "receiving from gateway UDP socket failed");
				return FALSE;
			}
			if (error != WSAEWOULDBLOCK)
				WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP transient recv error %d", error);
			break;
		}
		if (rc == 0)
			continue;

		rdgudp->wireInLength = WINPR_ASSERTING_INT_CAST(size_t, rc);
		if (rdgudp->state != RDGUDP_STATE_CONNECTED)
			WLog_Print(rdgudp->log, WLOG_DEBUG,
			           "RDGUDP wire RX %" PRIuz " bytes (hdr=0x%02" PRIx8 " 0x%02" PRIx8
			           " 0x%02" PRIx8 ")",
			           rdgudp->wireInLength, rdgudp->wireIn[0],
			           (rdgudp->wireInLength > 1) ? rdgudp->wireIn[1] : 0,
			           (rdgudp->wireInLength > 2) ? rdgudp->wireIn[2] : 0);
		const BOOL ok = rdgudp_drive_dtls(rdgudp);
		rdgudp->wireInLength = 0;
		if (!ok)
			return FALSE;
	}

	if (rdgudp->state == RDGUDP_STATE_DTLS_HANDSHAKE)
	{
		struct timeval tv = WINPR_C_ARRAY_INIT;
		if ((DTLSv1_get_timeout(rdgudp->ssl, &tv) == 1) && (tv.tv_sec == 0) && (tv.tv_usec == 0))
		{
			WLog_Print(rdgudp->log, WLOG_DEBUG, "RDGUDP DTLS handshake timeout, retransmitting");
			ERR_clear_error();
			const long rc = DTLSv1_handle_timeout(rdgudp->ssl);
			if (rc < 0)
			{
				rdgudp_log_ssl_errors(rdgudp, "DTLSv1_handle_timeout");
				rdgudp_fail(rdgudp, "DTLS handshake timed out");
				return FALSE;
			}
		}
	}
	else if (rdgudp->state == RDGUDP_STATE_CONNECTING)
	{
		const UINT64 now = rdgudp_now_ms(rdgudp);
		if (now - rdgudp->connectSentAt >= RDGUDP_CONNECT_RETRY_MS)
		{
			if (rdgudp->connectAttempts >= RDGUDP_CONNECT_MAX_ATTEMPTS)
			{
				rdgudp_fail(rdgudp, "CONNECT_PKT timed out waiting for CONNECT_PKT_RESP");
				return FALSE;
			}
			if (!rdgudp_send_connect_fragments(rdgudp))
			{
				rdgudp_fail(rdgudp, "failed to retransmit CONNECT_PKT");
				return FALSE;
			}
		}
	}

	return rdgudp->state != RDGUDP_STATE_FAILED;
}

BOOL rdgudp_send(rdpRdgUdp* rdgudp, const BYTE* data, size_t length)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(data || (length == 0));

	if (rdgudp->state != RDGUDP_STATE_CONNECTED)
		return FALSE;
	if ((length > UINT16_MAX) || (RDGUDP_HEADER_LEN + length > RDGUDP_MAX_DATAGRAM))
		return FALSE;

	BYTE pkt[RDGUDP_MAX_DATAGRAM] = WINPR_C_ARRAY_INIT;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, pkt, RDGUDP_HEADER_LEN + length);
	if (!s)
		return FALSE;

	/* [MS-TSGU] 2.2.11.5 DATA_PKT */
	Stream_Write_UINT16(s, RDGUDP_PKT_PAYLOAD);
	Stream_Write_UINT16(s, (UINT16)length);
	Stream_Write(s, data, length);

	const int total = WINPR_ASSERTING_INT_CAST(int, RDGUDP_HEADER_LEN + length);
	ERR_clear_error();
	const int rc = SSL_write(rdgudp->ssl, pkt, total);
	if (rc != total)
	{
		rdgudp_log_ssl_errors(rdgudp, "SSL_write DATA_PKT");
		rdgudp_fail(rdgudp, "failed to send DATA_PKT");
		return FALSE;
	}
	return TRUE;
}

static void rdgudp_send_disconnect(rdpRdgUdp* rdgudp)
{
	if (!rdgudp || !rdgudp->ssl || (rdgudp->state != RDGUDP_STATE_CONNECTED))
		return;

	/* [MS-TSGU] 2.2.11.6 DISC_PKT: 4-byte header + 8-byte discReason (best-effort). */
	BYTE pkt[RDGUDP_HEADER_LEN + 8u] = WINPR_C_ARRAY_INIT;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuf, pkt, sizeof(pkt));
	if (!s)
		return;

	Stream_Write_UINT16(s, RDGUDP_PKT_DISCONNECT);
	Stream_Write_UINT16(s, 8u);
	Stream_Write_UINT64(s, 0);

	ERR_clear_error();
	(void)SSL_write(rdgudp->ssl, pkt, WINPR_ASSERTING_INT_CAST(int, sizeof(pkt)));
	(void)SSL_shutdown(rdgudp->ssl);
}

void rdgudp_free(rdpRdgUdp* rdgudp)
{
	if (!rdgudp)
		return;

	rdgudp_send_disconnect(rdgudp);

	SSL_free(rdgudp->ssl); /* frees BIO before BIO_METHOD */
	SSL_CTX_free(rdgudp->ctx);
	BIO_meth_free(rdgudp->bioMethod);

	if (rdgudp->ownsSocket && (rdgudp->sockfd != INVALID_SOCKET))
		closesocket(rdgudp->sockfd);

	free(rdgudp->hostname);
	winpr_znfree(rdgudp->gatewayPublicKey, rdgudp->gatewayPublicKeyLength);
	winpr_znfree(rdgudp->authnCookie, rdgudp->authnCookieLength);
	free(rdgudp);
}

SOCKET rdgudp_get_socket(const rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);
	return rdgudp->sockfd;
}

RDGUDP_STATE rdgudp_get_state(const rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);
	return rdgudp->state;
}

UINT16 rdgudp_get_max_payload(const rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);
	return rdgudp->maxPayload;
}

UINT32 rdgudp_get_timeout(const rdpRdgUdp* rdgudp)
{
	WINPR_ASSERT(rdgudp);

	UINT64 timeout = 50;
	if (rdgudp->state == RDGUDP_STATE_DTLS_HANDSHAKE)
	{
		struct timeval tv = WINPR_C_ARRAY_INIT;
		if (DTLSv1_get_timeout(rdgudp->ssl, &tv) == 1)
		{
			const UINT64 ms = (UINT64)tv.tv_sec * 1000ull + ((UINT64)tv.tv_usec + 999ull) / 1000ull;
			if (ms < timeout)
				timeout = ms;
		}
	}
	else if (rdgudp->state == RDGUDP_STATE_CONNECTING)
	{
		const UINT64 now = rdgudp_now_ms(rdgudp);
		const UINT64 due = rdgudp->connectSentAt + RDGUDP_CONNECT_RETRY_MS;
		if (due <= now)
			return 0;
		if (due - now < timeout)
			timeout = due - now;
	}
	return WINPR_ASSERTING_INT_CAST(UINT32, timeout);
}

void rdgudp_set_send_isn(rdpRdgUdp* rdgudp, INT32 sendIsn)
{
	WINPR_ASSERT(rdgudp);
	rdgudp->sendIsn = sendIsn;
}

BOOL rdgudp_get_recv_isn(const rdpRdgUdp* rdgudp, UINT32* recvIsn)
{
	WINPR_ASSERT(rdgudp);
	WINPR_ASSERT(recvIsn);
	if (!rdgudp->hasRecvIsn)
		return FALSE;
	*recvIsn = (UINT32)rdgudp->recvIsn;
	return TRUE;
}

void rdgudp_set_clock(rdpRdgUdp* rdgudp, rdpRdgUdpClockFn clock, void* custom)
{
	WINPR_ASSERT(rdgudp);
	rdgudp->clock = clock;
	rdgudp->clockCustom = custom;
}
