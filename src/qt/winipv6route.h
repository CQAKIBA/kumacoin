#ifndef KUMACOIN_WINIPV6ROUTE_H
#define KUMACOIN_WINIPV6ROUTE_H

enum class WinIPv6RouteState
{
    Unavailable,
    NoAdvertisementAddress,
    DefaultRoutePresent,
    DefaultRouteMissing
};

WinIPv6RouteState GetWinIPv6RouteState(unsigned long& interfaceIndex);

#endif
