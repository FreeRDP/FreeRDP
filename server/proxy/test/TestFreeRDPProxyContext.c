#include <stdio.h>

#include <freerdp/client.h>
#include <freerdp/settings.h>
#include <freerdp/server/proxy/proxy_context.h>
#include <freerdp/private/proxy_client.h>

static UINT32 client_free_count;
static pRdpClientFree original_client_free;

static void counting_client_free(freerdp* instance, rdpContext* context)
{
	client_free_count++;
	if (original_client_free)
		original_client_free(instance, context);
}

/* The client context is owned by the proxy client thread, which releases it
 * when the thread terminates. proxyData must never free the client context,
 * otherwise the context would be released twice. */
int TestFreeRDPProxyContext(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	proxyData* pdata = nullptr;
	rdpSettings* settings = nullptr;
	pClientContext* pc = nullptr;

	pdata = proxy_data_new();
	if (!pdata)
		goto fail;

	settings = freerdp_settings_new(0);
	if (!settings)
		goto fail;

	pc = pf_context_create_client_context(settings);
	if (!pc)
		goto fail;

	freerdp_settings_free(settings);
	settings = nullptr;

	if (!pc->cctx.context.instance || !pc->cctx.context.instance->pClientEntryPoints)
		goto fail;

	original_client_free = pc->cctx.context.instance->pClientEntryPoints->ClientFree;
	pc->cctx.context.instance->pClientEntryPoints->ClientFree = counting_client_free;

	proxy_data_set_client_context(pdata, pc);
	if (proxy_data_get_client_context(pdata) != pc)
		goto fail;

	/* proxy_data_free must never release the client context, even when the
	 * context pointer is still set: the context is owned by the client thread
	 * and released when the thread terminates. */
	proxy_data_free(pdata);
	pdata = nullptr;

	if (client_free_count != 0)
		goto fail;

	/* Simulate the client thread terminating: it releases the context itself. */
	freerdp_client_context_free(&pc->cctx.context);
	pc = nullptr;

	if (client_free_count != 1)
		goto fail;

	rc = 0;
fail:
	if (settings)
		freerdp_settings_free(settings);
	if (pdata)
		proxy_data_free(pdata);
	if (pc)
		freerdp_client_context_free(&pc->cctx.context);
	return rc;
}
