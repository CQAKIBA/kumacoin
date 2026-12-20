#include "winipv6route.h"

#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

static bool IsInterfaceUp(NET_LUID luid)
{
    MIB_IF_ROW2 row = {};
    row.InterfaceLuid = luid;
    return GetIfEntry2(&row) == NO_ERROR && row.OperStatus == IfOperStatusUp;
}

WinIPv6RouteState GetWinIPv6RouteState(unsigned long& interfaceIndex)
{
    interfaceIndex = 0;
    PMIB_IPFORWARD_TABLE2 routes = nullptr;
    const DWORD routeResult = GetIpForwardTable2(AF_INET6, &routes);
    if (routeResult != NO_ERROR && routeResult != ERROR_NOT_FOUND)
        return WinIPv6RouteState::Unavailable;
    if (routes)
    {
        for (ULONG i = 0; i < routes->NumEntries; ++i)
        {
            const MIB_IPFORWARD_ROW2& route = routes->Table[i];
            if (route.DestinationPrefix.PrefixLength == 0 &&
                (route.Immortal || route.ValidLifetime != 0) && IsInterfaceUp(route.InterfaceLuid))
            {
                FreeMibTable(routes);
                return WinIPv6RouteState::DefaultRoutePresent;
            }
        }
        FreeMibTable(routes);
    }

    PMIB_UNICASTIPADDRESS_TABLE addresses = nullptr;
    const DWORD addressResult = GetUnicastIpAddressTable(AF_INET6, &addresses);
    if (addressResult == ERROR_NOT_FOUND)
        return WinIPv6RouteState::NoAdvertisementAddress;
    if (addressResult != NO_ERROR || !addresses)
        return WinIPv6RouteState::Unavailable;

    for (ULONG i = 0; i < addresses->NumEntries; ++i)
    {
        const MIB_UNICASTIPADDRESS_ROW& address = addresses->Table[i];
        const bool globalUnicast = (address.Address.Ipv6.sin6_addr.s6_addr[0] & 0xe0) == 0x20;
        if (globalUnicast && address.PrefixOrigin == IpPrefixOriginRouterAdvertisement &&
            address.DadState == IpDadStatePreferred && address.PreferredLifetime != 0 &&
            !address.SkipAsSource && IsInterfaceUp(address.InterfaceLuid))
        {
            interfaceIndex = address.InterfaceIndex;
            FreeMibTable(addresses);
            return WinIPv6RouteState::DefaultRouteMissing;
        }
    }

    FreeMibTable(addresses);
    return WinIPv6RouteState::NoAdvertisementAddress;
}
