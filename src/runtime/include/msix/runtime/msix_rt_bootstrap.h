/*
 * MSix runtime ABI 0.1: PROVISIONAL in-host consumer entry (topology T1, spec §3.1).
 *
 * In topology T1 the application loads the multiplayer client through its own plugin
 * mechanism, and a small bootstrap (part of the application's plugin) hands the client the
 * provider's entry point. This header fixes the two symbols such a consumer module exports,
 * so one bootstrap can host any consumer:
 *
 *   msix_rt_consumer_attach  [presentation, outside any provider callback]
 *       The consumer opens the provider with info->open, starts it and returns a session.
 *   msix_rt_consumer_detach  [presentation, outside any provider callback]
 *       The consumer stops and closes everything it opened. After it returns the bootstrap
 *       may unload the consumer module.
 */
#ifndef MSIX_RT_BOOTSTRAP_H
#define MSIX_RT_BOOTSTRAP_H

#include "msix/runtime/msix_rt_abi.h"

#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

#define MSIX_RT_CONSUMER_ATTACH_SYMBOL "msix_rt_consumer_attach"
#define MSIX_RT_CONSUMER_DETACH_SYMBOL "msix_rt_consumer_detach"

typedef struct msix_rt_attach_info {
    uint32_t struct_size;
    uint32_t abi_version;          /* the bootstrap's MSIX_RT_ABI_VERSION */
    msix_rt_provider_open_fn open; /* the provider's entry point */
    msix_rt_string_view args;      /* consumer configuration from the host; borrowed for the call */
} msix_rt_attach_info;

typedef msix_rt_result(MSIX_RT_CALL* msix_rt_consumer_attach_fn)(const msix_rt_attach_info* info,
                                                                 void** out_session) MSIX_RT_NOEXCEPT;
typedef void(MSIX_RT_CALL* msix_rt_consumer_detach_fn)(void* session) MSIX_RT_NOEXCEPT;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_BOOTSTRAP_H */
