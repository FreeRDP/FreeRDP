# FreeRDP: A Remote Desktop Protocol Implementation
# libfreerdp-core cmake build script
#
# Copyright 2012 Marc-Andre Moreau <marcandre.moreau@gmail.com>
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set(MODULE_NAME "freerdp-core")
set(MODULE_PREFIX "FREERDP_CORE")

# We use some fields that are only defined in linux 5.11+
check_symbol_exists(VMADDR_FLAG_TO_HOST "ctype.h;sys/socket.h;linux/vm_sockets.h" HAVE_AF_VSOCK_H)

freerdp_definition_add(EXT_PATH="${FREERDP_EXTENSION_PATH}")

freerdp_include_directory_add(${OPENSSL_INCLUDE_DIR})

set(${MODULE_PREFIX}_GATEWAY_DIR "gateway")

set(${MODULE_PREFIX}_GATEWAY_SRCS
    ${${MODULE_PREFIX}_GATEWAY_DIR}/gateway.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/gateway.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/tsg.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/tsg.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rdg.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rdg.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rdg_private.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_bind.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_bind.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_client.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_client.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_fault.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rpc_fault.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rts.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rts.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rts_signature.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/rts_signature.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/http.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/http.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/websocket.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/websocket.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/wst.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/wst.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/arm.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/arm.h
    ${${MODULE_PREFIX}_GATEWAY_DIR}/ncacn_http.c
    ${${MODULE_PREFIX}_GATEWAY_DIR}/ncacn_http.h
)

set(${MODULE_PREFIX}_SRCS
    simd.h
    state.h
    state.c
    utils.c
    utils.h
    streamdump.c
    activation.c
    activation.h
    gcc.c
    gcc.h
    mcs.c
    mcs.h
    nla.c
    nla.h
    smartcardlogon.c
    nego.c
    nego.h
    info.c
    info.h
    input.c
    input.h
    license.c
    license.h
    errinfo.c
    errbase.c
    errconnect.c
    errinfo.h
    security.c
    security.h
    settings.c
    settings.h
    orders.c
    orders.h
    freerdp.c
    plugin_services.c
    plugin_services.h
    graphics.c
    client.c
    client.h
    server.c
    server.h
    codecs.c
    metrics.c
    capabilities.c
    capabilities.h
    connection.c
    connection.h
    redirection.c
    redirection.h
    autodetect.c
    autodetect.h
    heartbeat.c
    heartbeat.h
    multitransport.c
    multitransport.h
    multitransport_internal.h
    conctrl.c
    conctrl.h
    timezone.c
    timezone.h
    childsession.c
    remote_shadow.c
    remote_shadow.h
    rdp.c
    rdp.h
    tcp.c
    tcp.h
    proxy.c
    proxy.h
    tpdu.c
    tpdu.h
    tpkt.c
    tpkt.h
    fastpath.c
    fastpath.h
    surface.c
    surface.h
    transport.c
    transport.h
    update.c
    update.h
    message.c
    message.h
    channels.c
    channels.h
    window.c
    window.h
    listener.c
    listener.h
    peer.c
    peer.h
    display.c
    display.h
    credssp_auth.c
    credssp_auth.h
    tsssp.c
    tsssp.h
    rdstls.c
    rdstls.h
    aad.c
    aad.h
    aad_cloud.c
    aad_cloud.h
    timer.c
    timer.h
)

set(${MODULE_PREFIX}_SRCS ${${MODULE_PREFIX}_SRCS} ${${MODULE_PREFIX}_GATEWAY_SRCS})

if(WITH_RDPEUDP)
  if(WITH_LIBRESSL OR NOT OPENSSL_FOUND)
    message(FATAL_ERROR "-DWITH_RDPEUDP=ON requires OpenSSL, it does not work with LibreSSL")
  endif()
  include(WarnExperimental)
  warn_experimental("UDP multitransport" "-DWITH_RDPEUDP=OFF")
  list(
    APPEND
    ${MODULE_PREFIX}_SRCS
    rdpudp.c
    rdpudp.h
    rdpemt.c
    rdpemt.h
    udplistener.h
    gateway/rdgudp.c
    gateway/rdgudp.h
    ice.c
    ice.h
  )
  if(WITH_RDPEUDP_SERVER)
    list(
      APPEND
      ${MODULE_PREFIX}_SRCS
      udplistener.c
      udplistener_internal.h
      udplistener_relay.c
      udpflow.c
      udpsocket.c
      multitransport_server.c
      server_tunnel.c
      server_tunnel.h
    )
  endif()
endif()

freerdp_module_add(${${MODULE_PREFIX}_SRCS})

if(WITH_LIBSMB2)
  freerdp_module_add(remote_shadow_rpc.c)
  freerdp_library_add(libsmb2)
  freerdp_pc_add_requires_private("libsmb2")
endif()

if(WIN32)
  set(${MODULE_PREFIX}_LIBS ${${MODULE_PREFIX}_LIBS} ws2_32)
  freerdp_library_add(ws2_32)
endif()

freerdp_library_add(${OPENSSL_LIBRARIES})
freerdp_pc_add_requires_private("libssl")

if(BUILD_TESTING)
  add_subdirectory(test)
endif()
