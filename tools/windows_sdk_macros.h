// Macros the Windows SDK defines that take ordinary words, forced into a
// Linux compile by tools/check_windows_sdk_macros.py: an identifier with one
// of these names compiles on Linux and macOS and can fail on Windows, where
// rocketnet_internal.h includes windows.h (NOMINMAX, so min and max are not
// here). Each expands as the SDK's does, or to something that breaks the same
// declarations: rpcndr.h (small, hyper), minwindef.h (near, far, NEAR, FAR,
// pascal, PASCAL, cdecl, CALLBACK, WINAPI, APIENTRY, CONST, IN, OUT, OPTIONAL,
// TRUE, FALSE), winnt.h (VOID, DELETE, MemoryBarrier), winbase.h (Yield,
// INFINITE, CopyMemory, ZeroMemory, FillMemory, MoveMemory,
// GetCurrentTime), combaseapi.h (interface).

#pragma once

#ifndef ROCKETNET_TOOLS_WINDOWS_SDK_MACROS_H
#define ROCKETNET_TOOLS_WINDOWS_SDK_MACROS_H

#define small char
#define hyper long long
#define near
#define far
#define NEAR
#define FAR
#define pascal
#define PASCAL
#define cdecl
#define CALLBACK
#define WINAPI
#define APIENTRY
#define CONST const
#define IN
#define OUT
#define OPTIONAL
#define TRUE 1
#define FALSE 0
#define VOID void
#define DELETE ( 0x00010000L )
#define MemoryBarrier() __sync_synchronize()
#define Yield()
#define INFINITE 0xFFFFFFFF
#define CopyMemory( destination, source, length ) memcpy( ( destination ), ( source ), ( length ) )
#define ZeroMemory( destination, length ) memset( ( destination ), 0, ( length ) )
#define FillMemory( destination, length, fill ) memset( ( destination ), ( fill ), ( length ) )
#define MoveMemory( destination, source, length ) memmove( ( destination ), ( source ), ( length ) )
#define GetCurrentTime() GetTickCount()
#define interface struct

#endif // ROCKETNET_TOOLS_WINDOWS_SDK_MACROS_H
