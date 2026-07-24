/** @file
  Common definitions for the UEFI iperf3-compatible client.

  Protocol details (state machine values, cookie size, wire framing) were
  verified against the esnet/iperf3 reference source (src/iperf_api.h,
  src/iperf_client_api.c, src/iperf_tcp.c, src/iperf_server_api.c).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _IPERF3_H_
#define _IPERF3_H_

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/DebugLib.h>
#include <Library/ShellCEntryLib.h>
#include <Protocol/Tcp4.h>
#include <Protocol/Udp4.h>

//
// iperf3 wire protocol constants (must match src/iperf_api.h in esnet/iperf3)
//
#define IPERF3_COOKIE_SIZE  37

#define IPERF3_TEST_START        1
#define IPERF3_TEST_RUNNING      2
#define IPERF3_TEST_END          4
#define IPERF3_PARAM_EXCHANGE    9
#define IPERF3_CREATE_STREAMS    10
#define IPERF3_SERVER_TERMINATE  11
#define IPERF3_CLIENT_TERMINATE  12
#define IPERF3_EXCHANGE_RESULTS  13
#define IPERF3_DISPLAY_RESULTS   14
#define IPERF3_IPERF_START       15
#define IPERF3_IPERF_DONE        16
#define IPERF3_ACCESS_DENIED     (-1)
#define IPERF3_SERVER_ERROR      (-2)

#define IPERF3_DEFAULT_PORT       5201
#define IPERF3_DEFAULT_DURATION   10
#define IPERF3_DEFAULT_BLKSIZE    (128 * 1024)

//
// UDP wire format (src/iperf_udp.c, src/iperf.h). The "connect" handshake
// magic values are written via a raw native-endian memcpy in the
// reference code (no htonl) -- these are the little-endian values (the
// #if BYTE_ORDER==BIG_ENDIAN branch in iperf.h is irrelevant here, we're
// only ever running on X64). Per-packet header fields (sec/usec/pcount)
// ARE htonl'd in the reference code and must be too here.
//
#define IPERF3_UDP_CONNECT_MSG    0x36373839  // "6789" on the wire, LE hosts
#define IPERF3_UDP_CONNECT_REPLY  0x39383736  // "9876" on the wire, LE hosts
#define IPERF3_UDP_HDR_SIZE       12          // sec(4) + usec(4) + pcount(4), all BE32
#define IPERF3_DEFAULT_UDP_BLKSIZE  1460
#define IPERF3_UDP_RATE_BPS       (1024 * 1024) // default -u rate, 1 Mbit/s (UDP_RATE)

//
// Thin wrapper around an EFI_TCP4_PROTOCOL child instance, used for both
// the control connection and the (single, v1) data connection.
//
typedef struct {
  EFI_HANDLE           NicHandle;
  EFI_HANDLE           ChildHandle;
  EFI_TCP4_PROTOCOL    *Tcp4;
  BOOLEAN               HasChild;
} IPERF3_TCP_CONN;

//
// A single outstanding (non-blocking) receive, used by the server to
// watch the control connection and the data connection at the same
// time -- the UEFI analog of select()ing two fds in the reference
// server's iperf_run_server() loop (iperf_server_api.c).
//
typedef struct {
  EFI_TCP4_IO_TOKEN       Token;
  EFI_TCP4_RECEIVE_DATA   RxData;
  BOOLEAN                 EventValid;
} IPERF3_ASYNC_RECV;

//
// Thin wrapper around an EFI_UDP4_PROTOCOL child instance.
//
typedef struct {
  EFI_HANDLE           NicHandle;
  EFI_HANDLE           ChildHandle;
  EFI_UDP4_PROTOCOL    *Udp4;
  BOOLEAN              HasChild;
} IPERF3_UDP_CONN;

//
// Outstanding (non-blocking) UDP receive -- same role as
// IPERF3_ASYNC_RECV, used to watch the TCP control connection and the
// UDP data socket at the same time.
//
// Unlike TCP4, UDP4's Receive() doesn't take a caller-supplied buffer:
// the driver hands back a pointer to ITS OWN memory in RxData (to be
// released via RxData.RecycleSignal once the caller is done reading
// it), so OutBuffer/OutBufferSize here just remember where
// Iperf3UdpRecvAsyncPoll() should copy the datagram once it arrives.
//
typedef struct {
  EFI_UDP4_COMPLETION_TOKEN  Token;
  EFI_UDP4_RECEIVE_DATA      RxData;
  BOOLEAN                    EventValid;
  UINT8                      *OutBuffer;
  UINTN                      OutBufferSize;
} IPERF3_UDP_ASYNC_RECV;

//
// RFC 1889 (secs. 6.3.1, A.8) interarrival jitter estimator, tracked in
// microseconds with integer math (no floating point in UEFI builds).
//
typedef struct {
  BOOLEAN  HasPrev;
  INT64    PrevTransitUs;
  INT64    JitterUs;
} IPERF3_JITTER_STATE;

//
// NetTcp4.c
//

/**
  Locate the first NIC that offers EFI_TCP4_SERVICE_BINDING_PROTOCOL and
  return its handle. In a real deployment with multiple NICs this would
  need a way to disambiguate; v1 just takes the first one.
**/
EFI_STATUS
Iperf3FindTcp4Nic (
  OUT EFI_HANDLE  *NicHandle
  );

/**
  Create a TCP4 child on NicHandle, open EFI_TCP4_PROTOCOL on it, and
  configure it as an active (client) instance connecting to
  RemoteAddress:RemotePort using a DHCP/default-assigned local address.
**/
EFI_STATUS
Iperf3TcpOpenActive (
  IN  EFI_HANDLE         NicHandle,
  IN  EFI_IPv4_ADDRESS   *RemoteAddress,
  IN  UINT16             RemotePort,
  OUT IPERF3_TCP_CONN    *Conn
  );

/**
  Issue Connect() and block (via Poll()) until the three-way handshake
  completes or TimeoutSeconds elapses.
**/
EFI_STATUS
Iperf3TcpConnectBlocking (
  IN IPERF3_TCP_CONN  *Conn,
  IN UINTN            TimeoutSeconds
  );

/**
  Create a TCP4 child on NicHandle, open EFI_TCP4_PROTOCOL on it, and
  configure it as a passive (server) instance listening on LocalPort
  across all interfaces reachable via NicHandle's default address.
**/
EFI_STATUS
Iperf3TcpOpenPassive (
  IN  EFI_HANDLE       NicHandle,
  IN  UINT16           LocalPort,
  OUT IPERF3_TCP_CONN  *Conn
  );

/**
  Block (via Poll()) until a new connection arrives on ListenConn, then
  wrap the driver-created child handle (EFI_TCP4_LISTEN_TOKEN's
  NewChildHandle) as a ready-to-use IPERF3_TCP_CONN. ListenConn itself
  is untouched and can Accept() again immediately, mirroring how the
  reference server accept()s repeatedly on one listening socket for
  both the control connection and every data connection that follows
  (iperf_tcp_accept() in iperf_tcp.c calls accept() on test->listener,
  not a second socket).
**/
EFI_STATUS
Iperf3TcpAcceptBlocking (
  IN  IPERF3_TCP_CONN  *ListenConn,
  OUT IPERF3_TCP_CONN  *NewConn,
  IN  UINTN            TimeoutSeconds  // 0 = wait forever
  );

/**
  Queue a receive for up to Length bytes without blocking. Poll it with
  Iperf3TcpRecvAsyncPoll(). Used by the server to watch the control
  connection (for TEST_END) and the data connection (for incoming
  bytes) at the same time -- the UEFI equivalent of select()ing two
  fds, which is what iperf_run_server()'s main loop does natively.
**/
EFI_STATUS
Iperf3TcpRecvAsyncStart (
  IN  IPERF3_TCP_CONN     *Conn,
  OUT UINT8               *Buffer,
  IN  UINTN               Length,
  OUT IPERF3_ASYNC_RECV   *Async
  );

/**
  Drive one Poll() on Conn and check whether the async receive queued
  by Iperf3TcpRecvAsyncStart() has completed. Returns TRUE (and closes
  the token's event) once it has; ActualLength/CompletionStatus are
  only valid then. Returns FALSE if still pending.
**/
BOOLEAN
Iperf3TcpRecvAsyncPoll (
  IN  IPERF3_TCP_CONN     *Conn,
  IN OUT IPERF3_ASYNC_RECV *Async,
  OUT UINTN               *ActualLength,
  OUT EFI_STATUS          *CompletionStatus
  );

/**
  Cancel an outstanding async receive queued by Iperf3TcpRecvAsyncStart()
  and close its event. Safe to call on an Async that's already been
  completed/closed by Iperf3TcpRecvAsyncPoll() (no-op in that case).
**/
VOID
Iperf3TcpRecvAsyncAbort (
  IN     IPERF3_TCP_CONN     *Conn,
  IN OUT IPERF3_ASYNC_RECV   *Async
  );

//
// NetUdp4.c
//

/**
  Create a UDP4 child on NicHandle and "connect" it to RemoteAddress:
  RemotePort (Configure() with RemoteAddress set) -- BSD connected-socket
  style: Iperf3UdpSend()/Iperf3UdpRecv{,Async}() can then omit an explicit
  destination/won't see traffic from any other peer. Used by the client,
  which always knows the server's address upfront.
**/
EFI_STATUS
Iperf3UdpOpenConnected (
  IN  EFI_HANDLE        NicHandle,
  IN  EFI_IPv4_ADDRESS  *RemoteAddress,
  IN  UINT16            RemotePort,
  OUT IPERF3_UDP_CONN   *Conn
  );

/**
  Create a UDP4 child on NicHandle bound to LocalPort, accepting
  datagrams from any source (RemoteAddress left at 0.0.0.0). Used by the
  server, which doesn't know the client's address until its first
  datagram arrives -- see Iperf3UdpRecv()'s SrcAddr/SrcPort OUT params.
**/
EFI_STATUS
Iperf3UdpOpenUnconnected (
  IN  EFI_HANDLE       NicHandle,
  IN  UINT16           LocalPort,
  OUT IPERF3_UDP_CONN  *Conn
  );

/**
  Send one datagram, blocking (via Poll()) until the Transmit token
  completes. If DestAddr is NULL, the instance's configured RemoteAddress
  (Iperf3UdpOpenConnected()) is used; otherwise DestAddr:DestPort is
  passed as explicit per-packet UdpSessionData (required for an
  unconnected/server-side instance, whose RemoteAddress is 0).
**/
EFI_STATUS
Iperf3UdpSend (
  IN IPERF3_UDP_CONN   *Conn,
  IN UINT8             *Buffer,
  IN UINTN             Length,
  IN EFI_IPv4_ADDRESS  *DestAddr  OPTIONAL,
  IN UINT16            DestPort
  );

/**
  Receive one datagram, blocking (via Poll()) up to TimeoutSeconds (0 =
  forever). *ActualLength is the datagram size (truncated to
  BufferSize if larger -- shouldn't happen for anything this code
  sends/expects). SrcAddr/SrcPort, if non-NULL, are filled from the
  packet's UdpSession -- this is how the server learns the client's
  address from its first datagram.
**/
EFI_STATUS
Iperf3UdpRecv (
  IN  IPERF3_UDP_CONN   *Conn,
  OUT UINT8             *Buffer,
  IN  UINTN             BufferSize,
  OUT UINTN             *ActualLength,
  OUT EFI_IPv4_ADDRESS  *SrcAddr  OPTIONAL,
  OUT UINT16            *SrcPort  OPTIONAL,
  IN  UINTN             TimeoutSeconds
  );

/**
  Queue a receive without blocking. Poll with Iperf3UdpRecvAsyncPoll().
  Mirrors Iperf3TcpRecvAsyncStart() -- used to watch the TCP control
  connection and this UDP socket at the same time.
**/
EFI_STATUS
Iperf3UdpRecvAsyncStart (
  IN  IPERF3_UDP_CONN        *Conn,
  OUT UINT8                  *Buffer,
  IN  UINTN                  BufferSize,
  OUT IPERF3_UDP_ASYNC_RECV  *Async
  );

/**
  Drive one Poll() on Conn and check whether the async receive queued by
  Iperf3UdpRecvAsyncStart() has completed. Returns TRUE (and closes the
  token's event) once it has.
**/
BOOLEAN
Iperf3UdpRecvAsyncPoll (
  IN  IPERF3_UDP_CONN        *Conn,
  IN OUT IPERF3_UDP_ASYNC_RECV *Async,
  OUT UINTN                  *ActualLength,
  OUT EFI_IPv4_ADDRESS       *SrcAddr  OPTIONAL,
  OUT UINT16                 *SrcPort  OPTIONAL,
  OUT EFI_STATUS             *CompletionStatus
  );

/**
  Cancel an outstanding async receive and close its event. Safe to call
  on an Async already completed/closed by Iperf3UdpRecvAsyncPoll().
**/
VOID
Iperf3UdpRecvAsyncAbort (
  IN     IPERF3_UDP_CONN        *Conn,
  IN OUT IPERF3_UDP_ASYNC_RECV  *Async
  );

/**
  Close the UDP4 child.
**/
VOID
Iperf3UdpClose (
  IN OUT IPERF3_UDP_CONN  *Conn
  );

/**
  Write exactly Length bytes, blocking (via Poll()) until the Transmit
  token completes. Mirrors iperf3's Nwrite().
**/
EFI_STATUS
Iperf3TcpSend (
  IN IPERF3_TCP_CONN  *Conn,
  IN UINT8            *Buffer,
  IN UINTN            Length
  );

/**
  Read exactly Length bytes, blocking (via Poll()), retrying short
  completions until the full amount has been received. Mirrors iperf3's
  Nread().
**/
EFI_STATUS
Iperf3TcpRecv (
  IN  IPERF3_TCP_CONN  *Conn,
  OUT UINT8            *Buffer,
  IN  UINTN            Length
  );

/**
  Gracefully close the connection and destroy the TCP4 child.
**/
VOID
Iperf3TcpClose (
  IN OUT IPERF3_TCP_CONN  *Conn
  );

//
// Iperf3Proto.c
//

/**
  Fill Cookie[0..IPERF3_COOKIE_SIZE-1] with a NUL-terminated 36-character
  ASCII token. It only needs to be unique per test, not to match iperf3's
  own RNG algorithm -- the server compares it byte-for-byte between the
  control and data connections, it never re-derives it.
**/
VOID
Iperf3MakeCookie (
  OUT CHAR8  Cookie[IPERF3_COOKIE_SIZE]
  );

/**
  Build the minimal send_parameters() JSON body iperf3 servers accept
  (unset fields simply keep the server's own defaults -- verified against
  get_parameters() in iperf_api.c). Returns the AsciiStrLen of the JSON
  written into Buffer (NOT NUL-counted, matches JSON_write's use of
  strlen()).
**/
UINTN
Iperf3BuildParamsJson (
  OUT CHAR8    *Buffer,
  IN  UINTN    BufferSize,
  IN  UINTN    DurationSeconds,
  IN  BOOLEAN  Udp,
  IN  BOOLEAN  Reverse
  );

/**
  Scan a (compact, no-whitespace -- matches both our own writer and
  cJSON_PrintUnformatted) JSON blob for "\"Key\":true". Not a real JSON
  parser -- just enough to read back the couple of fields the v1 server
  actually needs to act on (get_parameters() in the reference client is
  the full version of this).
**/
BOOLEAN
Iperf3JsonGetBool (
  IN CONST CHAR8  *Json,
  IN CONST CHAR8  *Key
  );

/**
  Scan a compact JSON blob for "\"Key\":<digits>" and return the parsed
  value, or DefaultValue if the key isn't present.
**/
UINTN
Iperf3JsonGetUint (
  IN CONST CHAR8  *Json,
  IN CONST CHAR8  *Key,
  IN UINTN        DefaultValue
  );

/**
  Build a minimal send_results() JSON body for a single stream.
  StartMs/EndMs are elapsed milliseconds since the stream began (UEFI
  builds avoid floating point, so start_time/end_time are emitted as
  whole seconds). JitterUs/Packets/Lost are UDP-receiver-only fields
  (see IPERF3_JITTER_STATE) -- pass 0 for TCP or for the UDP sender
  side, which doesn't compute any of these.
**/
UINTN
Iperf3BuildResultsJson (
  OUT CHAR8   *Buffer,
  IN  UINTN   BufferSize,
  IN  UINT64  BytesTransferred,
  IN  UINT64  StartMs,
  IN  UINT64  EndMs,
  IN  UINT32  JitterUs,
  IN  UINT32  Packets,
  IN  UINT32  Lost
  );

/**
  Pack the 12-byte iperf3 UDP per-datagram header (sec, usec, packet
  count, all big-endian) at the start of Buffer. Verified against
  iperf_udp_send()'s non-64-bit-counter path in iperf_udp.c (the
  default -- see udp_counters_64bit in iperf_api.c, off unless a client
  explicitly negotiates it, which this code never does).
**/
VOID
Iperf3UdpBuildPacketHeader (
  OUT UINT8   *Buffer,
  IN  UINT32  Sec,
  IN  UINT32  Usec,
  IN  UINT32  PacketCount
  );

/**
  Unpack a 12-byte iperf3 UDP per-datagram header. Buffer must be at
  least IPERF3_UDP_HDR_SIZE bytes (caller checks the datagram was at
  least that large before calling).
**/
VOID
Iperf3UdpParsePacketHeader (
  IN  CONST UINT8  *Buffer,
  OUT UINT32       *Sec,
  OUT UINT32       *Usec,
  OUT UINT32       *PacketCount
  );

/**
  Read the current wall-clock time as (Sec, Usec) via gRT->GetTime().
  Precision is whatever the platform's runtime clock actually offers --
  on real EDK2 ports the RTC backing this is not guaranteed to update
  faster than once a second, so UDP jitter numbers computed from it are
  best-effort (documented v1 limitation, not something worth building a
  custom TSC-based clock for here).
**/
VOID
Iperf3GetTimeSecUsec (
  OUT UINT32  *Sec,
  OUT UINT32  *Usec
  );

/**
  Feed one packet's (SentSec,SentUsec)/(ArrivalSec,ArrivalUsec) pair
  into the RFC 1889 interarrival jitter estimator. First call on a
  fresh State just primes PrevTransitUs and leaves JitterUs at 0
  (mirrors the reference "first_packet" special case in
  iperf_udp_recv()).
**/
VOID
Iperf3JitterUpdate (
  IN OUT IPERF3_JITTER_STATE  *State,
  IN     UINT32                SentSec,
  IN     UINT32                SentUsec,
  IN     UINT32                ArrivalSec,
  IN     UINT32                ArrivalUsec
  );

/**
  Send a length-prefixed JSON blob: 4-byte big-endian length followed by
  the JSON bytes (JSON_write's wire format in iperf_api.c).
**/
EFI_STATUS
Iperf3SendJson (
  IN IPERF3_TCP_CONN  *Conn,
  IN CHAR8            *Json,
  IN UINTN             JsonLen
  );

/**
  Read and discard a length-prefixed JSON blob (JSON_read's wire format),
  keeping the control channel byte-aligned for the next state read. If
  OutBuffer is non-NULL, the raw JSON text is copied there (best effort,
  truncated to OutBufferSize).
**/
EFI_STATUS
Iperf3RecvAndDrainJson (
  IN  IPERF3_TCP_CONN  *Conn,
  OUT CHAR8            *OutBuffer  OPTIONAL,
  IN  UINTN            OutBufferSize
  );

//
// Iperf3Client.c
//

/**
  Run a single-stream iperf3 client test (the "iperf3 -c <host>"
  default: client is the sender/uploads) against Server:Port for
  DurationSeconds. The control connection is always TCP (that's the
  iperf3 protocol itself, regardless of the data protocol -- see
  iperf_tcp_listen() being used for the control socket unconditionally
  in the reference server); Udp selects TCP vs UDP for the DATA
  connection only. If Reverse is TRUE, roles flip (-R): the server
  sends and this client receives, but the client still initiates the
  control and data connections and is still the side that decides when
  the test ends.
**/
EFI_STATUS
Iperf3RunClient (
  IN EFI_IPv4_ADDRESS  *ServerAddress,
  IN UINT16            Port,
  IN UINTN             DurationSeconds,
  IN BOOLEAN           Udp,
  IN BOOLEAN           Reverse
  );

//
// Iperf3Server.c
//

/**
  Run a single-stream iperf3 server (the "iperf3 -s" default: server is
  the receiver, unless a client requests -R) on Port. Serves one test at
  a time, looping forever to accept the next one -- matches the
  reference server's persistent accept loop, just without concurrent-
  client support (v1 scope). TCP vs UDP for each test's data connection
  is decided per-test from the client's own params JSON ("udp" field),
  same as the reference server. Only returns on an unrecoverable local
  error (e.g. failed to open the listening socket); per-test errors are
  logged and the loop continues.
**/
EFI_STATUS
Iperf3RunServer (
  IN UINT16  Port
  );

#endif // _IPERF3_H_
