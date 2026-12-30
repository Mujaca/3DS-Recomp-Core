/* Huelle fuer die Header von d3d11.h, siehe windows.h. */
#include <windows.h>
#ifndef POSIX_RPC_H
#define POSIX_RPC_H
#define __RPC_FAR
#define __RPC_USER
#define __RPC_STUB
#define __RPC__in
#define __RPC__out
#define __RPC__inout
#define __RPC__deref_out
typedef void *RPC_IF_HANDLE;
typedef void IRpcStubBuffer, IRpcChannelBuffer;
typedef void *PRPC_MESSAGE;
#endif
