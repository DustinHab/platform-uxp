/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "GetAddrInfo.h"
#include "mozilla/net/DNS.h"
#include "prnetdb.h"
#include "nsHostResolver.h"
#include "nsError.h"
#include "mozilla/Mutex.h"
#include "nsAutoPtr.h"
#include "mozilla/StaticPtr.h"
#include "MainThreadUtils.h"
#include "mozilla/DebugOnly.h"
#include "mozilla/net/DNS.h"
#include <algorithm>
#include "prerror.h"

#include "mozilla/Logging.h"

#if defined(XP_MACOSX) && (defined(__ppc__) || defined(__powerpc__))
// On Mac OS X 10.4/10.5 every getaddrinfo() call goes through
// DirectoryService, which parses all of /etc/hosts again for each lookup.
// With a hosts based block list (MVPS, ~10,000 lines) that costs a G4 about
// 0.3 s of CPU and wall time per new host name. Read /etc/hosts once
// ourselves and ask the DNS servers directly through libresolv instead;
// anything unusual still goes through getaddrinfo.
#define DIRECT_DNS_AVAILABLE 1
#include <dlfcn.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <resolv.h>
#include "nsClassHashtable.h"
#include "nsHashKeys.h"
#include "nsReadableUtils.h"
#include "nsString.h"
#include "nsTArray.h"
#include "prinrval.h"
#endif

#if DNSQUERY_AVAILABLE
// There is a bug in windns.h where the type of parameter ppQueryResultsSet for
// DnsQuery_A is dependent on UNICODE being set. It should *always* be
// PDNS_RECORDA, but if UNICODE is set it is PDNS_RECORDW. To get around this
// we make sure that UNICODE is unset.
#undef UNICODE
#include <ws2tcpip.h>
#undef GetAddrInfo
#include <windns.h>
#endif

namespace mozilla {
namespace net {

static LazyLogModule gGetAddrInfoLog("GetAddrInfo");
#define LOG(msg, ...) \
  MOZ_LOG(gGetAddrInfoLog, LogLevel::Debug, ("[DNS]: " msg, ##__VA_ARGS__))
#define LOG_WARNING(msg, ...) \
  MOZ_LOG(gGetAddrInfoLog, LogLevel::Warning, ("[DNS]: " msg, ##__VA_ARGS__))

#if DNSQUERY_AVAILABLE
////////////////////////////
// WINDOWS IMPLEMENTATION //
////////////////////////////

// Ensure consistency of PR_* and AF_* constants to allow for legacy usage of
// PR_* constants with this API.
static_assert(PR_AF_INET == AF_INET && PR_AF_INET6 == AF_INET6
    && PR_AF_UNSPEC == AF_UNSPEC, "PR_AF_* must match AF_*");

// We intentionally leak this mutex. This is because we can run into a
// situation where the worker threads are still running until the process
// is actually fully shut down, and at any time one of those worker
// threads can access gDnsapiInfoLock.
static OffTheBooksMutex* gDnsapiInfoLock = nullptr;

struct DnsapiInfo
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(DnsapiInfo);

  HMODULE mLibrary;
  decltype(&DnsQuery_A) mDnsQueryFunc;
  decltype(&DnsFree) mDnsFreeFunc;

private:
  // This will either be called during shutdown of the GetAddrInfo module, or
  // when a worker thread is done doing a lookup (ie: within
  // _GetAddrInfo_Windows). Note that the lock must be held when this is
  // called.
  ~DnsapiInfo()
  {
    if (gDnsapiInfoLock) {
      gDnsapiInfoLock->AssertCurrentThreadOwns();
    } else {
      MOZ_ASSERT_UNREACHABLE("No mutex available during GetAddrInfo "
                             "shutdown.");
      return;
    }

    LOG("Freeing Dnsapi.dll");
    MOZ_ASSERT(mLibrary);
    DebugOnly<BOOL> rv = FreeLibrary(mLibrary);
    NS_WARNING_ASSERTION(rv, "Failed to free Dnsapi.dll.");
  }
};

static StaticRefPtr<DnsapiInfo> gDnsapiInfo;

static MOZ_ALWAYS_INLINE nsresult
_GetAddrInfoInit_Windows()
{
  // This is necessary to ensure strict thread safety because if two threads
  // run this function at the same time they can potentially create two
  // mutexes.
  MOZ_ASSERT(NS_IsMainThread(),
             "Do not initialize GetAddrInfo off main thread!");

  if (!gDnsapiInfoLock) {
    gDnsapiInfoLock = new OffTheBooksMutex("GetAddrInfo.cpp::gDnsapiInfoLock");
  }
  OffTheBooksMutexAutoLock lock(*gDnsapiInfoLock);

  if (gDnsapiInfo) {
    MOZ_ASSERT_UNREACHABLE("GetAddrInfo is being initialized multiple times!");
    return NS_ERROR_ALREADY_INITIALIZED;
  }

  HMODULE library = LoadLibraryA("Dnsapi.dll");
  if (NS_WARN_IF(!library)) {
    return NS_ERROR_FAILURE;
  }

  FARPROC dnsQueryFunc = GetProcAddress(library, "DnsQuery_A");
  FARPROC dnsFreeFunc = GetProcAddress(library, "DnsFree");
  if (NS_WARN_IF(!dnsQueryFunc) || NS_WARN_IF(!dnsFreeFunc)) {
    DebugOnly<BOOL> rv = FreeLibrary(library);
    NS_WARNING_ASSERTION(rv, "Failed to free Dnsapi.dll.");
    return NS_ERROR_FAILURE;
  }

  DnsapiInfo* info = new DnsapiInfo;
  info->mLibrary = library;
  info->mDnsQueryFunc = (decltype(info->mDnsQueryFunc)) dnsQueryFunc;
  info->mDnsFreeFunc = (decltype(info->mDnsFreeFunc)) dnsFreeFunc;
  gDnsapiInfo = info;

  return NS_OK;
}

static MOZ_ALWAYS_INLINE nsresult
_GetAddrInfoShutdown_Windows()
{
  OffTheBooksMutexAutoLock lock(*gDnsapiInfoLock);

  if (NS_WARN_IF(!gDnsapiInfo) || NS_WARN_IF(!gDnsapiInfoLock)) {
    MOZ_ASSERT_UNREACHABLE("GetAddrInfo not initialized!");
    return NS_ERROR_NOT_INITIALIZED;
  }

  gDnsapiInfo = nullptr;

  return NS_OK;
}

// If successful, returns in aResult a TTL value that is smaller or
// equal with the one already there. Gets the TTL value by calling
// to dnsapi->mDnsQueryFunc and iterating through the returned
// records to find the one with the smallest TTL value.
static MOZ_ALWAYS_INLINE nsresult
_GetMinTTLForRequestType_Windows(DnsapiInfo * dnsapi, const char* aHost,
                                 uint16_t aRequestType, unsigned int* aResult)
{
  MOZ_ASSERT(dnsapi);
  MOZ_ASSERT(aHost);
  MOZ_ASSERT(aResult);

  PDNS_RECORDA dnsData = nullptr;
  DNS_STATUS status = dnsapi->mDnsQueryFunc(
    aHost,
    aRequestType,
    (DNS_QUERY_STANDARD | DNS_QUERY_NO_NETBT | DNS_QUERY_NO_HOSTS_FILE
      | DNS_QUERY_NO_MULTICAST | DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE
      | DNS_QUERY_DONT_RESET_TTL_VALUES),
    nullptr,
    &dnsData,
    nullptr);
  if (status == DNS_INFO_NO_RECORDS || status == DNS_ERROR_RCODE_NAME_ERROR
      || !dnsData) {
    LOG("No DNS records found for %s. status=%X. aRequestType = %X\n",
        aHost, status, aRequestType);
    return NS_ERROR_FAILURE;
  } else if (status != NOERROR) {
    LOG_WARNING("DnsQuery_A failed with status %X.\n", status);
    return NS_ERROR_UNEXPECTED;
  }

  for (PDNS_RECORDA curRecord = dnsData; curRecord; curRecord = curRecord->pNext) {
    // Only records in the answer section are important
    if (curRecord->Flags.S.Section != DnsSectionAnswer) {
      continue;
    }

    if (curRecord->wType == aRequestType) {
      *aResult = std::min<unsigned int>(*aResult, curRecord->dwTtl);
    } else {
      LOG("Received unexpected record type %u in response for %s.\n",
          curRecord->wType, aHost);
    }
  }

  dnsapi->mDnsFreeFunc(dnsData, DNS_FREE_TYPE::DnsFreeRecordList);
  return NS_OK;
}

static MOZ_ALWAYS_INLINE nsresult
_GetTTLData_Windows(const char* aHost, uint16_t* aResult, uint16_t aAddressFamily)
{
  MOZ_ASSERT(aHost);
  MOZ_ASSERT(aResult);
  if (aAddressFamily != PR_AF_UNSPEC &&
      aAddressFamily != PR_AF_INET &&
      aAddressFamily != PR_AF_INET6) {
    return NS_ERROR_UNEXPECTED;
  }

  RefPtr<DnsapiInfo> dnsapi = nullptr;
  {
    OffTheBooksMutexAutoLock lock(*gDnsapiInfoLock);
    dnsapi = gDnsapiInfo;
  }

  if (!dnsapi) {
    LOG_WARNING("GetAddrInfo has been shutdown or has not been initialized.");
    return NS_ERROR_NOT_INITIALIZED;
  }

  // In order to avoid using ANY records which are not always implemented as a
  // "Gimme what you have" request in hostname resolvers, we should send A
  // and/or AAAA requests, based on the address family requested.
  unsigned int ttl = -1;
  if (aAddressFamily == PR_AF_UNSPEC || aAddressFamily == PR_AF_INET) {
    _GetMinTTLForRequestType_Windows(dnsapi, aHost, DNS_TYPE_A, &ttl);
  }
  if (aAddressFamily == PR_AF_UNSPEC || aAddressFamily == PR_AF_INET6) {
    _GetMinTTLForRequestType_Windows(dnsapi, aHost, DNS_TYPE_AAAA, &ttl);
  }

  {
    // dnsapi's destructor is not thread-safe, so we release explicitly here
    OffTheBooksMutexAutoLock lock(*gDnsapiInfoLock);
    dnsapi = nullptr;
  }

  if (ttl == -1) {
    LOG("No useable TTL found.");
    return NS_ERROR_FAILURE;
  }

  *aResult = ttl;
  return NS_OK;
}
#endif

////////////////////////////////////
// PORTABLE RUNTIME IMPLEMENTATION//
////////////////////////////////////

static MOZ_ALWAYS_INLINE nsresult
_GetAddrInfo_Portable(const char* aCanonHost, uint16_t aAddressFamily,
                      uint16_t aFlags, const char* aNetworkInterface,
                      AddrInfo** aAddrInfo)
{
  MOZ_ASSERT(aCanonHost);
  MOZ_ASSERT(aAddrInfo);

  // We accept the same aFlags that nsHostResolver::ResolveHost accepts, but we
  // need to translate the aFlags into a form that PR_GetAddrInfoByName
  // accepts.
  int prFlags = PR_AI_ADDRCONFIG;
  if (!(aFlags & nsHostResolver::RES_CANON_NAME)) {
    prFlags |= PR_AI_NOCANONNAME;
  }

  // We need to remove IPv4 records manually because PR_GetAddrInfoByName
  // doesn't support PR_AF_INET6.
  bool disableIPv4 = aAddressFamily == PR_AF_INET6;
  if (disableIPv4) {
    aAddressFamily = PR_AF_UNSPEC;
  }

  PRAddrInfo* prai = PR_GetAddrInfoByName(aCanonHost, aAddressFamily, prFlags);

  if (!prai) {
    return NS_ERROR_UNKNOWN_HOST;
  }

  const char* canonName = nullptr;
  if (aFlags & nsHostResolver::RES_CANON_NAME) {
    canonName = PR_GetCanonNameFromAddrInfo(prai);
  }

  bool filterNameCollision = !(aFlags & nsHostResolver::RES_ALLOW_NAME_COLLISION);
  nsAutoPtr<AddrInfo> ai(new AddrInfo(aCanonHost, prai, disableIPv4,
                                      filterNameCollision, canonName));
  PR_FreeAddrInfo(prai);
  if (ai->mAddresses.isEmpty()) {
    return NS_ERROR_UNKNOWN_HOST;
  }

  *aAddrInfo = ai.forget();

  return NS_OK;
}

#if DIRECT_DNS_AVAILABLE
///////////////////////////////////////
// DIRECT LOOKUP (POWERPC MAC OS X)  //
///////////////////////////////////////

typedef int (*ResNinitFn)(res_state);
typedef int (*ResNqueryFn)(res_state, const char*, int, int, u_char*, int);
typedef void (*ResNdestroyFn)(res_state);
typedef int (*NsInitparseFn)(const u_char*, int, ns_msg*);
typedef int (*NsParserrFn)(ns_msg*, ns_sect, int, ns_rr*);
typedef int (*DnExpandFn)(const u_char*, const u_char*, const u_char*, char*, int);

static ResNinitFn sResNinit = nullptr;
static ResNqueryFn sResNquery = nullptr;
static ResNdestroyFn sResNdestroy = nullptr;
static NsInitparseFn sNsInitparse = nullptr;
static NsParserrFn sNsParserr = nullptr;
static DnExpandFn sDnExpand = nullptr;

// Names from /etc/hosts with their IPv4 addresses (network byte order); a
// name listed only with IPv6 addresses has an empty array. Like the mutex,
// the table is never freed because resolver threads may outlive shutdown.
typedef nsClassHashtable<nsCStringHashKey, nsTArray<uint32_t>> HostsTable;
static OffTheBooksMutex* gHostsLock = nullptr;
static HostsTable* gHosts = nullptr;
static time_t gHostsMTime = 0;
static off_t gHostsSize = -1;
static bool gHaveIPv6 = false;
static bool gIPv6Known = false;
static PRIntervalTime gIPv6CheckedAt = 0;

static void
_InitDirect()
{
  if (gHostsLock) {
    return;
  }
  gHostsLock = new OffTheBooksMutex("GetAddrInfo direct lookup");
  void* lib = dlopen("/usr/lib/libresolv.9.dylib", RTLD_LAZY | RTLD_LOCAL);
  if (!lib) {
    LOG_WARNING("libresolv not available, using getaddrinfo.\n");
    return;
  }
  sResNinit = (ResNinitFn) dlsym(lib, "res_9_ninit");
  sResNdestroy = (ResNdestroyFn) dlsym(lib, "res_9_ndestroy");
  sNsInitparse = (NsInitparseFn) dlsym(lib, "res_9_ns_initparse");
  sNsParserr = (NsParserrFn) dlsym(lib, "res_9_ns_parserr");
  sDnExpand = (DnExpandFn) dlsym(lib, "res_9_dn_expand");
  ResNqueryFn query = (ResNqueryFn) dlsym(lib, "res_9_nquery");
  if (sResNinit && sResNdestroy && sNsInitparse && sNsParserr && sDnExpand) {
    sResNquery = query;  // only set once everything else is there
  }
}

// gHostsLock must be held.
static void
_LoadHostsFile()
{
  struct stat sb;
  if (stat("/etc/hosts", &sb) != 0) {
    sb.st_mtime = 0;
    sb.st_size = 0;
  }
  if (gHosts && sb.st_mtime == gHostsMTime && sb.st_size == gHostsSize) {
    return;
  }
  delete gHosts;
  gHosts = new HostsTable();
  gHostsMTime = sb.st_mtime;
  gHostsSize = sb.st_size;
  FILE* f = fopen("/etc/hosts", "r");
  if (!f) {
    return;
  }
  char line[1024];
  while (fgets(line, sizeof(line), f)) {
    char* comment = strchr(line, '#');
    if (comment) {
      *comment = '\0';
    }
    char* state = nullptr;
    char* address = strtok_r(line, " \t\r\n", &state);
    if (!address) {
      continue;
    }
    struct in_addr in4;
    bool isIPv4 = inet_pton(AF_INET, address, &in4) == 1;
    if (!isIPv4 && !strchr(address, ':')) {
      continue;
    }
    char* name;
    while ((name = strtok_r(nullptr, " \t\r\n", &state))) {
      nsAutoCString key(name);
      ToLowerCase(key);
      nsTArray<uint32_t>* list = gHosts->LookupOrAdd(key);
      if (isIPv4) {
        list->AppendElement(in4.s_addr);
      }
    }
  }
  fclose(f);
  LOG("Read %u names from /etc/hosts.\n", gHosts->Count());
}

// Whether this machine has a routable IPv6 address (checked every 30 s).
// gHostsLock must be held.
static bool
_HaveGlobalIPv6()
{
  PRIntervalTime now = PR_IntervalNow();
  if (gIPv6Known && PR_IntervalToSeconds(now - gIPv6CheckedAt) < 30) {
    return gHaveIPv6;
  }
  gIPv6Known = true;
  gIPv6CheckedAt = now;
  gHaveIPv6 = false;
  struct ifaddrs* list;
  if (getifaddrs(&list) != 0) {
    gHaveIPv6 = true;  // unknown: let getaddrinfo decide
    return true;
  }
  for (struct ifaddrs* i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6) {
      continue;
    }
    const struct in6_addr* a =
      &reinterpret_cast<struct sockaddr_in6*>(i->ifa_addr)->sin6_addr;
    if (!IN6_IS_ADDR_LOOPBACK(a) && !IN6_IS_ADDR_LINKLOCAL(a)) {
      gHaveIPv6 = true;
      break;
    }
  }
  freeifaddrs(list);
  return gHaveIPv6;
}

// Asks the DNS servers from /etc/resolv.conf for the A records of aHost and
// follows the CNAME chain. Returns NS_OK, NS_ERROR_UNKNOWN_HOST when the name
// does not exist, or NS_ERROR_NOT_AVAILABLE to fall back to getaddrinfo.
static nsresult
_QueryDNS(const nsACString& aHost, bool aIPv4Only, nsTArray<uint32_t>& aAddrs,
          nsACString& aCanonName)
{
  struct __res_state* st =
    static_cast<struct __res_state*>(calloc(1, sizeof(struct __res_state)));
  if (!st) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  if (sResNinit(st) != 0) {
    free(st);
    return NS_ERROR_NOT_AVAILABLE;
  }
  st->retrans = 3;
  st->retry = 2;
  u_char answer[4096];
  nsAutoCString host(aHost);
  int len = sResNquery(st, host.get(), ns_c_in, ns_t_a, answer, sizeof(answer));
  int herr = st->res_h_errno;
  sResNdestroy(st);
  free(st);
  if (len < 0) {
    // HOST_NOT_FOUND is NXDOMAIN; NO_DATA means the name has no IPv4 address.
    if (herr == HOST_NOT_FOUND || (herr == NO_DATA && aIPv4Only)) {
      return NS_ERROR_UNKNOWN_HOST;
    }
    return NS_ERROR_NOT_AVAILABLE;
  }
  ns_msg msg;
  if (sNsInitparse(answer, len, &msg) != 0) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  int count = ns_msg_count(msg, ns_s_an);
  nsAutoCString current(aHost);
  for (int hops = 0; hops < 10; hops++) {
    bool followed = false;
    for (int i = 0; i < count; i++) {
      ns_rr rr;
      if (sNsParserr(&msg, ns_s_an, i, &rr) != 0) {
        return NS_ERROR_NOT_AVAILABLE;
      }
      if (ns_rr_type(rr) != ns_t_cname || ns_rr_class(rr) != ns_c_in ||
          strcasecmp(ns_rr_name(rr), current.get()) != 0) {
        continue;
      }
      char target[NS_MAXDNAME];
      if (sDnExpand(ns_msg_base(msg), ns_msg_end(msg), ns_rr_rdata(rr),
                    target, sizeof(target)) < 0) {
        return NS_ERROR_NOT_AVAILABLE;
      }
      current.Assign(target);
      ToLowerCase(current);
      followed = true;
      break;
    }
    if (!followed) {
      break;
    }
  }
  for (int i = 0; i < count; i++) {
    ns_rr rr;
    if (sNsParserr(&msg, ns_s_an, i, &rr) != 0) {
      return NS_ERROR_NOT_AVAILABLE;
    }
    if (ns_rr_type(rr) == ns_t_a && ns_rr_class(rr) == ns_c_in &&
        ns_rr_rdlen(rr) == 4 && strcasecmp(ns_rr_name(rr), current.get()) == 0) {
      uint32_t ip;
      memcpy(&ip, ns_rr_rdata(rr), 4);
      aAddrs.AppendElement(ip);
    }
  }
  if (aAddrs.IsEmpty()) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  aCanonName = current;
  return NS_OK;
}

// /etc/hosts first, then DNS. Returns NS_ERROR_NOT_AVAILABLE for everything
// getaddrinfo should handle: other address families or interfaces, IPv6
// capable machines, names listed in /etc/hosts with IPv6 only, single label
// and .local names, and any DNS trouble.
static nsresult
_GetAddrInfo_Direct(const char* aHost, uint16_t aAddressFamily,
                    uint16_t aFlags, const char* aNetworkInterface,
                    AddrInfo** aAddrInfo)
{
  if (!sResNquery || (aNetworkInterface && aNetworkInterface[0]) ||
      (aAddressFamily != PR_AF_INET && aAddressFamily != PR_AF_UNSPEC)) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  nsAutoCString host(aHost);
  ToLowerCase(host);
  if (!host.IsEmpty() && host.Last() == '.') {
    host.Truncate(host.Length() - 1);
  }
  struct in_addr in4;
  struct in6_addr in6;
  if (host.IsEmpty() || inet_pton(AF_INET, host.get(), &in4) == 1 ||
      inet_pton(AF_INET6, host.get(), &in6) == 1) {
    return NS_ERROR_NOT_AVAILABLE;
  }

  AutoTArray<uint32_t, 8> addrs;
  {
    OffTheBooksMutexAutoLock lock(*gHostsLock);
    if (aAddressFamily == PR_AF_UNSPEC && _HaveGlobalIPv6()) {
      return NS_ERROR_NOT_AVAILABLE;
    }
    _LoadHostsFile();
    nsTArray<uint32_t>* listed = gHosts->Get(host);
    if (listed) {
      if (listed->IsEmpty()) {
        return NS_ERROR_NOT_AVAILABLE;
      }
      addrs.AppendElements(*listed);
    }
  }

  nsAutoCString canonName(host);
  if (addrs.IsEmpty()) {
    if (host.FindChar('.') == kNotFound ||
        StringEndsWith(host, NS_LITERAL_CSTRING(".local"))) {
      return NS_ERROR_NOT_AVAILABLE;
    }
    nsresult rv = _QueryDNS(host, aAddressFamily == PR_AF_INET, addrs, canonName);
    if (NS_FAILED(rv)) {
      LOG("Direct lookup of %s: %s.\n", host.get(),
          rv == NS_ERROR_UNKNOWN_HOST ? "unknown host" : "using getaddrinfo");
      return rv;
    }
  }

  const char* cname = nullptr;
  if (aFlags & nsHostResolver::RES_CANON_NAME) {
    cname = canonName.get();
  }
  bool filterNameCollision = !(aFlags & nsHostResolver::RES_ALLOW_NAME_COLLISION);
  const uint32_t nameCollisionAddr = htonl(0x7f003535); // 127.0.53.53
  nsAutoPtr<AddrInfo> ai(new AddrInfo(aHost, cname));
  for (uint32_t i = 0; i < addrs.Length(); i++) {
    uint32_t ip = addrs[i];
    if (filterNameCollision && ip == nameCollisionAddr) {
      continue;
    }
    PRNetAddr addr;
    memset(&addr, 0, sizeof(addr));
    addr.inet.family = PR_AF_INET;
    addr.inet.ip = ip;
    ai->AddAddress(new NetAddrElement(&addr));
  }
  if (ai->mAddresses.isEmpty()) {
    return NS_ERROR_UNKNOWN_HOST;
  }
  *aAddrInfo = ai.forget();
  return NS_OK;
}
#endif // DIRECT_DNS_AVAILABLE

//////////////////////////////////////
// COMMON/PLATFORM INDEPENDENT CODE //
//////////////////////////////////////
nsresult
GetAddrInfoInit() {
  LOG("Initializing GetAddrInfo.\n");

#if DIRECT_DNS_AVAILABLE
  _InitDirect();
#endif

#if DNSQUERY_AVAILABLE
  return _GetAddrInfoInit_Windows();
#else
  return NS_OK;
#endif
}

nsresult
GetAddrInfoShutdown() {
  LOG("Shutting down GetAddrInfo.\n");

#if DNSQUERY_AVAILABLE
  return _GetAddrInfoShutdown_Windows();
#else
  return NS_OK;
#endif
}

nsresult
GetAddrInfo(const char* aHost, uint16_t aAddressFamily, uint16_t aFlags,
            const char* aNetworkInterface, AddrInfo** aAddrInfo, bool aGetTtl)
{
  if (NS_WARN_IF(!aHost) || NS_WARN_IF(!aAddrInfo)) {
    return NS_ERROR_NULL_POINTER;
  }

#if DNSQUERY_AVAILABLE
  // The GetTTLData needs the canonical name to function properly
  if (aGetTtl) {
    aFlags |= nsHostResolver::RES_CANON_NAME;
  }
#endif

  *aAddrInfo = nullptr;
  nsresult rv = NS_ERROR_NOT_AVAILABLE;
#if DIRECT_DNS_AVAILABLE
  rv = _GetAddrInfo_Direct(aHost, aAddressFamily, aFlags, aNetworkInterface,
                           aAddrInfo);
#endif
  if (rv == NS_ERROR_NOT_AVAILABLE) {
    rv = _GetAddrInfo_Portable(aHost, aAddressFamily, aFlags,
                               aNetworkInterface, aAddrInfo);
  }

#if DNSQUERY_AVAILABLE
  if (aGetTtl && NS_SUCCEEDED(rv)) {
    // Figure out the canonical name, or if that fails, just use the host name
    // we have.
    const char *name = nullptr;
    if (*aAddrInfo != nullptr && (*aAddrInfo)->mCanonicalName) {
      name = (*aAddrInfo)->mCanonicalName;
    } else {
      name = aHost;
    }

    LOG("Getting TTL for %s (cname = %s).", aHost, name);
    uint16_t ttl = 0;
    nsresult ttlRv = _GetTTLData_Windows(name, &ttl, aAddressFamily);
    if (NS_SUCCEEDED(ttlRv)) {
      (*aAddrInfo)->ttl = ttl;
      LOG("Got TTL %u for %s (name = %s).", ttl, aHost, name);
    } else {
      LOG_WARNING("Could not get TTL for %s (cname = %s).", aHost, name);
    }
  }
#endif

  return rv;
}

} // namespace net
} // namespace mozilla
