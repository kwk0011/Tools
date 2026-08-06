/** @file
  Single-stream TCP iperf3 server (the "iperf3 -s" default: server is the
  receiver). Serves one test at a time; no concurrent-client support.

  Control-flow sequence verified against the reference implementation:
    - iperf_accept() / iperf_run_server()'s main select() loop in
      iperf_server_api.c
    - iperf_tcp_accept() calling accept() on the SAME listening socket
      used for the control connection (iperf_tcp.c) -- there is no
      separate "data port"; every data-stream connection is just
      another accept() on the control listener, matched to a test via
      its cookie.
    - iperf_handle_message_server()'s state switch, iperf_server_api.c

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"

STATIC volatile UINTN  mServerTickCount = 0;

STATIC
VOID
EFIAPI
OnServerTimerTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mServerTickCount++;
}

STATIC
EFI_STATUS
RecvState (
  IN  IPERF3_TCP_CONN  *Conn,
  OUT INT8             *State
  )
{
  return Iperf3TcpRecv (Conn, (UINT8 *)State, sizeof (*State));
}

STATIC
EFI_STATUS
SendState (
  IN IPERF3_TCP_CONN  *Conn,
  IN INT8              State
  )
{
  return Iperf3TcpSend (Conn, (UINT8 *)&State, sizeof (State));
}

//
// Concurrently watches the control connection for TEST_END while
// receiving data on the data connection -- the UEFI analog of
// iperf_run_server()'s select() over both fds. Returns EFI_SUCCESS
// once TEST_END is observed (with *BytesReceived/*EndMs filled in),
// or an error if either connection fails first.
//
STATIC
EFI_STATUS
ReceiveDataUntilTestEnd (
  IN  IPERF3_TCP_CONN  *Control,
  IN  IPERF3_TCP_CONN  *Data,
  OUT UINT64           *BytesReceived,
  OUT UINT64           *EndMs
  )
{
  EFI_STATUS          Status;
  EFI_EVENT            TimerEvent;
  IPERF3_ASYNC_RECV    ControlAsync;
  IPERF3_ASYNC_RECV    DataAsync;
  INT8                 ControlByte;
  UINT8                *DataBuffer;
  UINTN                ActualLength;
  EFI_STATUS           CompletionStatus;
  BOOLEAN              Done;

  *BytesReceived = 0;
  Done           = FALSE;

  DataBuffer = AllocatePool (IPERF3_DEFAULT_BLKSIZE);
  if (DataBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mServerTickCount = 0;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnServerTimerTick, NULL, &TimerEvent);
  if (EFI_ERROR (Status)) {
    FreePool (DataBuffer);
    return Status;
  }

  gBS->SetTimer (TimerEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (100));

  Status = Iperf3TcpRecvAsyncStart (Control, (UINT8 *)&ControlByte, sizeof (ControlByte), &ControlAsync);
  if (EFI_ERROR (Status)) {
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  Status = Iperf3TcpRecvAsyncStart (Data, DataBuffer, IPERF3_DEFAULT_BLKSIZE, &DataAsync);
  if (EFI_ERROR (Status)) {
    Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  Status = EFI_SUCCESS;

  while (!Done) {
    if (Iperf3TcpRecvAsyncPoll (Control, &ControlAsync, &ActualLength, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus) || (ActualLength == 0)) {
        Print (L"\niperf3: control connection dropped mid-test: %r\n", CompletionStatus);
        Iperf3TcpRecvAsyncAbort (Data, &DataAsync);
        Status = EFI_ERROR (CompletionStatus) ? CompletionStatus : EFI_CONNECTION_FIN;
        Done   = TRUE;
      } else if (ControlByte != IPERF3_TEST_END) {
        Print (L"\niperf3: expected TEST_END mid-test, got state %d\n", ControlByte);
        Iperf3TcpRecvAsyncAbort (Data, &DataAsync);
        Status = EFI_PROTOCOL_ERROR;
        Done   = TRUE;
      } else {
        // Normal end of test: data phase is over.
        Iperf3TcpRecvAsyncAbort (Data, &DataAsync);
        Done = TRUE;
      }

      continue;
    }

    if (Iperf3TcpRecvAsyncPoll (Data, &DataAsync, &ActualLength, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus)) {
        Print (L"\niperf3: data connection error: %r\n", CompletionStatus);
        Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
        Status = CompletionStatus;
        Done   = TRUE;
        continue;
      }

      *BytesReceived += ActualLength;

      Status = Iperf3TcpRecvAsyncStart (Data, DataBuffer, IPERF3_DEFAULT_BLKSIZE, &DataAsync);
      if (EFI_ERROR (Status)) {
        Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
        Done = TRUE;
      }

      continue;
    }

    gBS->Stall (1000); // 1 ms
  }

  *EndMs = mServerTickCount * 100;

  gBS->SetTimer (TimerEvent, TimerCancel, 0);
  gBS->CloseEvent (TimerEvent);
  FreePool (DataBuffer);

  return Status;
}

//
// Reverse-mode (-R) counterpart: we're the sender here, but the client
// is still authoritative on when the test ends -- iperf_run_client()'s
// done-check runs unconditionally regardless of test->mode, so the
// client always sends TEST_END itself no matter which side is sending
// data. We keep sending blocks, checking between each one (non-
// blockingly) whether TEST_END has arrived yet, plus a generous
// self-timeout safety net in case the client never shows up at all.
//
STATIC
EFI_STATUS
SendDataUntilTestEnd (
  IN  IPERF3_TCP_CONN  *Control,
  IN  IPERF3_TCP_CONN  *Data,
  IN  UINTN            DurationSeconds,
  OUT UINT64           *BytesSent,
  OUT UINT64           *EndMs
  )
{
  EFI_STATUS          Status;
  EFI_EVENT            TimerEvent;
  IPERF3_ASYNC_RECV    ControlAsync;
  INT8                 ControlByte;
  UINT8                *DataBuffer;
  UINTN                ActualLength;
  EFI_STATUS           CompletionStatus;
  UINTN                SafetyTicks;
  BOOLEAN              Done;

  *BytesSent = 0;
  Done       = FALSE;

  DataBuffer = AllocatePool (IPERF3_DEFAULT_BLKSIZE);
  if (DataBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mServerTickCount = 0;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnServerTimerTick, NULL, &TimerEvent);
  if (EFI_ERROR (Status)) {
    FreePool (DataBuffer);
    return Status;
  }

  gBS->SetTimer (TimerEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (100));

  Status = Iperf3TcpRecvAsyncStart (Control, (UINT8 *)&ControlByte, sizeof (ControlByte), &ControlAsync);
  if (EFI_ERROR (Status)) {
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  // +10s grace beyond the client's own requested duration before we give
  // up on ever seeing TEST_END -- not the elaborate multi-RTT grace
  // period the reference server computes (create_server_timers()), just
  // enough to not hang forever on a dead client.
  SafetyTicks = (DurationSeconds + 10) * 10;
  Status      = EFI_SUCCESS;

  while (!Done) {
    if (Iperf3TcpRecvAsyncPoll (Control, &ControlAsync, &ActualLength, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus) || (ActualLength == 0)) {
        Print (L"\niperf3: control connection dropped mid-test: %r\n", CompletionStatus);
        Status = EFI_ERROR (CompletionStatus) ? CompletionStatus : EFI_CONNECTION_FIN;
      } else if (ControlByte != IPERF3_TEST_END) {
        Print (L"\niperf3: expected TEST_END mid-test, got state %d\n", ControlByte);
        Status = EFI_PROTOCOL_ERROR;
      }

      Done = TRUE;
      continue;
    }

    if (mServerTickCount >= SafetyTicks) {
      Print (L"\niperf3: warning: never received TEST_END, stopping after safety timeout\n");
      Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
      Done = TRUE;
      continue;
    }

    Status = Iperf3TcpSend (Data, DataBuffer, IPERF3_DEFAULT_BLKSIZE);
    if (EFI_ERROR (Status)) {
      Print (L"\niperf3: data send failed: %r\n", Status);
      Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
      Done = TRUE;
      continue;
    }

    *BytesSent += IPERF3_DEFAULT_BLKSIZE;
  }

  *EndMs = mServerTickCount * 100;

  gBS->SetTimer (TimerEvent, TimerCancel, 0);
  gBS->CloseEvent (TimerEvent);
  FreePool (DataBuffer);

  return Status;
}

//
// UDP counterpart of ReceiveDataUntilTestEnd(): concurrently watches
// the (always-TCP) control connection for TEST_END while receiving UDP
// datagrams, doing the same RFC 1889 jitter update and forward-gap loss
// counting as the reference iperf_udp_recv() (see Iperf3JitterUpdate()
// and the client's mirror-image copy of this same gap logic).
//
STATIC
EFI_STATUS
ReceiveUdpDataUntilTestEnd (
  IN  IPERF3_TCP_CONN      *Control,
  IN  IPERF3_UDP_CONN      *Data,
  OUT UINT64               *BytesReceived,
  OUT UINT64               *EndMs,
  OUT IPERF3_JITTER_STATE  *Jitter,
  OUT UINT32               *Packets,
  OUT UINT32               *Lost
  )
{
  EFI_STATUS              Status;
  EFI_EVENT                TimerEvent;
  IPERF3_ASYNC_RECV         ControlAsync;
  IPERF3_UDP_ASYNC_RECV     DataAsync;
  INT8                      ControlByte;
  UINT8                     *DataBuffer;
  UINTN                     ActualLength;
  EFI_STATUS                CompletionStatus;
  BOOLEAN                   Done;

  *BytesReceived = 0;
  *Packets       = 0;
  *Lost          = 0;
  ZeroMem (Jitter, sizeof (*Jitter));
  Done = FALSE;

  DataBuffer = AllocatePool (IPERF3_DEFAULT_UDP_BLKSIZE);
  if (DataBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mServerTickCount = 0;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnServerTimerTick, NULL, &TimerEvent);
  if (EFI_ERROR (Status)) {
    FreePool (DataBuffer);
    return Status;
  }

  gBS->SetTimer (TimerEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (100));

  Status = Iperf3TcpRecvAsyncStart (Control, (UINT8 *)&ControlByte, sizeof (ControlByte), &ControlAsync);
  if (EFI_ERROR (Status)) {
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  Status = Iperf3UdpRecvAsyncStart (Data, DataBuffer, IPERF3_DEFAULT_UDP_BLKSIZE, &DataAsync);
  if (EFI_ERROR (Status)) {
    Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  Status = EFI_SUCCESS;

  while (!Done) {
    if (Iperf3TcpRecvAsyncPoll (Control, &ControlAsync, &ActualLength, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus) || (ActualLength == 0)) {
        Print (L"\niperf3: control connection dropped mid-test: %r\n", CompletionStatus);
        Iperf3UdpRecvAsyncAbort (Data, &DataAsync);
        Status = EFI_ERROR (CompletionStatus) ? CompletionStatus : EFI_CONNECTION_FIN;
        Done   = TRUE;
      } else if (ControlByte != IPERF3_TEST_END) {
        Print (L"\niperf3: expected TEST_END mid-test, got state %d\n", ControlByte);
        Iperf3UdpRecvAsyncAbort (Data, &DataAsync);
        Status = EFI_PROTOCOL_ERROR;
        Done   = TRUE;
      } else {
        Iperf3UdpRecvAsyncAbort (Data, &DataAsync);
        Done = TRUE;
      }

      continue;
    }

    if (Iperf3UdpRecvAsyncPoll (Data, &DataAsync, &ActualLength, NULL, NULL, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus)) {
        Print (L"\niperf3: UDP data connection error: %r\n", CompletionStatus);
        Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
        Status = CompletionStatus;
        Done   = TRUE;
        continue;
      }

      if (ActualLength >= IPERF3_UDP_HDR_SIZE) {
        UINT32  Sec, Usec, PacketCount;
        UINT32  ArrivalSec, ArrivalUsec;

        Iperf3UdpParsePacketHeader (DataBuffer, &Sec, &Usec, &PacketCount);
        Iperf3GetTimeSecUsec (&ArrivalSec, &ArrivalUsec);
        Iperf3JitterUpdate (Jitter, Sec, Usec, ArrivalSec, ArrivalUsec);

        if (PacketCount > *Packets + 1) {
          *Lost += (PacketCount - 1) - *Packets;
        }

        if (PacketCount > *Packets) {
          *Packets = PacketCount;
        }

        *BytesReceived += ActualLength;
      }

      Status = Iperf3UdpRecvAsyncStart (Data, DataBuffer, IPERF3_DEFAULT_UDP_BLKSIZE, &DataAsync);
      if (EFI_ERROR (Status)) {
        Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
        Done = TRUE;
      }

      continue;
    }

    gBS->Stall (1000); // 1 ms
  }

  *EndMs = mServerTickCount * 100;

  gBS->SetTimer (TimerEvent, TimerCancel, 0);
  gBS->CloseEvent (TimerEvent);
  FreePool (DataBuffer);

  return Status;
}

//
// UDP counterpart of SendDataUntilTestEnd() (-R + -u combined): same
// "client is still authoritative, we just watch for its TEST_END while
// pacing our own sends" structure, with a fixed inter-packet Stall()
// instead of the reference client's timer-driven pacing (see
// Iperf3RunClient()'s identical simplification).
//
STATIC
EFI_STATUS
SendUdpDataUntilTestEnd (
  IN  IPERF3_TCP_CONN   *Control,
  IN  IPERF3_UDP_CONN   *Data,
  IN  EFI_IPv4_ADDRESS  *DestAddr,
  IN  UINT16            DestPort,
  IN  UINTN             DurationSeconds,
  OUT UINT64            *BytesSent,
  OUT UINT64            *EndMs,
  OUT UINT32            *Packets
  )
{
  EFI_STATUS          Status;
  EFI_EVENT            TimerEvent;
  IPERF3_ASYNC_RECV     ControlAsync;
  INT8                  ControlByte;
  UINT8                 *DataBuffer;
  UINTN                 ActualLength;
  EFI_STATUS            CompletionStatus;
  UINTN                 SafetyTicks;
  UINTN                 InterPacketDelayUs;
  BOOLEAN               Done;

  *BytesSent = 0;
  *Packets   = 0;
  Done       = FALSE;

  DataBuffer = AllocateZeroPool (IPERF3_DEFAULT_UDP_BLKSIZE);
  if (DataBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mServerTickCount = 0;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnServerTimerTick, NULL, &TimerEvent);
  if (EFI_ERROR (Status)) {
    FreePool (DataBuffer);
    return Status;
  }

  gBS->SetTimer (TimerEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (100));

  Status = Iperf3TcpRecvAsyncStart (Control, (UINT8 *)&ControlByte, sizeof (ControlByte), &ControlAsync);
  if (EFI_ERROR (Status)) {
    gBS->SetTimer (TimerEvent, TimerCancel, 0);
    gBS->CloseEvent (TimerEvent);
    FreePool (DataBuffer);
    return Status;
  }

  SafetyTicks        = (DurationSeconds + 10) * 10;
  InterPacketDelayUs = (UINTN)DivU64x32 (MultU64x32 (IPERF3_DEFAULT_UDP_BLKSIZE * 8, 1000000), IPERF3_UDP_RATE_BPS);
  Status             = EFI_SUCCESS;

  while (!Done) {
    if (Iperf3TcpRecvAsyncPoll (Control, &ControlAsync, &ActualLength, &CompletionStatus)) {
      if (EFI_ERROR (CompletionStatus) || (ActualLength == 0)) {
        Print (L"\niperf3: control connection dropped mid-test: %r\n", CompletionStatus);
        Status = EFI_ERROR (CompletionStatus) ? CompletionStatus : EFI_CONNECTION_FIN;
      } else if (ControlByte != IPERF3_TEST_END) {
        Print (L"\niperf3: expected TEST_END mid-test, got state %d\n", ControlByte);
        Status = EFI_PROTOCOL_ERROR;
      }

      Done = TRUE;
      continue;
    }

    if (mServerTickCount >= SafetyTicks) {
      Print (L"\niperf3: warning: never received TEST_END, stopping after safety timeout\n");
      Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
      Done = TRUE;
      continue;
    }

    (*Packets)++;

    {
      UINT32  Sec, Usec;

      Iperf3GetTimeSecUsec (&Sec, &Usec);
      Iperf3UdpBuildPacketHeader (DataBuffer, Sec, Usec, *Packets);
    }

    Status = Iperf3UdpSend (Data, DataBuffer, IPERF3_DEFAULT_UDP_BLKSIZE, DestAddr, DestPort);
    if (EFI_ERROR (Status)) {
      Print (L"\niperf3: UDP send failed: %r\n", Status);
      Iperf3TcpRecvAsyncAbort (Control, &ControlAsync);
      Done = TRUE;
      continue;
    }

    *BytesSent += IPERF3_DEFAULT_UDP_BLKSIZE;
    gBS->Stall (InterPacketDelayUs);
  }

  *EndMs = mServerTickCount * 100;

  gBS->SetTimer (TimerEvent, TimerCancel, 0);
  gBS->CloseEvent (TimerEvent);
  FreePool (DataBuffer);

  return Status;
}

//
// Serves exactly one test to completion: accept control connection,
// PARAM_EXCHANGE, accept+verify the data connection, run the data
// phase, exchange results, and clean up. Errors are local to this one
// test -- the caller keeps accepting the next one regardless.
//
STATIC
EFI_STATUS
ServeOneTest (
  IN IPERF3_TCP_CONN  *Listener,
  IN UINT16           Port
  )
{
  EFI_STATUS            Status;
  IPERF3_TCP_CONN       Control;
  IPERF3_TCP_CONN       TcpData;
  IPERF3_UDP_CONN       UdpData;
  EFI_IPv4_ADDRESS      UdpClientAddr;
  UINT16                UdpClientPort;
  CHAR8                 ControlCookie[IPERF3_COOKIE_SIZE];
  CHAR8                 DataCookie[IPERF3_COOKIE_SIZE];
  CHAR8                 JsonBuf[512];
  CHAR8                 ParamsJson[512];
  UINTN                 JsonLen;
  INT8                  State;
  UINT64                BytesTransferred;
  UINT64                EndMs;
  UINT32                JitterUs;
  UINT32                Packets;
  UINT32                Lost;
  IPERF3_JITTER_STATE   JitterState;
  BOOLEAN               ControlOpen;
  BOOLEAN               DataOpen;
  BOOLEAN               Reverse;
  BOOLEAN               Udp;
  UINTN                 Duration;

  ControlOpen = FALSE;
  DataOpen    = FALSE;
  Udp         = FALSE;
  JitterUs    = 0;
  Packets     = 0;
  Lost        = 0;

  Status = Iperf3TcpAcceptBlocking (Listener, &Control, 0);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: accept (control) failed: %r\n", Status);
    return Status;
  }

  ControlOpen = TRUE;
  Print (L"iperf3: accepted control connection, waiting for cookie...\n");

  Status = Iperf3TcpRecv (&Control, (UINT8 *)ControlCookie, IPERF3_COOKIE_SIZE);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to read cookie: %r\n", Status);
    goto Cleanup;
  }

  Status = SendState (&Control, IPERF3_PARAM_EXCHANGE);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send PARAM_EXCHANGE: %r\n", Status);
    goto Cleanup;
  }

  //
  // v1 only looks at "reverse" and "time" -- the rest keeps the
  // server's implicit defaults (documented v1 limitation: a client
  // asking for -P >1 or -u will connect fine but only its first TCP
  // data stream will ever be serviced). "time" only matters in reverse
  // mode, where we become the sender and need our own duration
  // awareness (see SendDataUntilTestEnd()) -- in normal mode the
  // client alone decides when to stop, so we don't need it.
  //
  Status = Iperf3RecvAndDrainJson (&Control, ParamsJson, sizeof (ParamsJson));
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to read parameters: %r\n", Status);
    goto Cleanup;
  }

  Reverse  = Iperf3JsonGetBool (ParamsJson, "reverse");
  Udp      = Iperf3JsonGetBool (ParamsJson, "udp");
  Duration = Iperf3JsonGetUint (ParamsJson, "time", IPERF3_DEFAULT_DURATION);

  Status = SendState (&Control, IPERF3_CREATE_STREAMS);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send CREATE_STREAMS: %r\n", Status);
    goto Cleanup;
  }

  if (Udp) {
    UINTN   ActualLen;
    UINT32  ConnectReply;

    //
    // UDP has no listen()/accept(): open a fresh socket bound to the
    // same port and wait for the client's first datagram, which is
    // also how we learn its address (iperf_udp_accept() in
    // iperf_udp.c). No cookie involved on this path -- see
    // Iperf3RunClient()'s file header.
    //
    Status = Iperf3UdpOpenUnconnected (Listener->NicHandle, Port, &UdpData);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to open UDP data socket: %r\n", Status);
      goto Cleanup;
    }

    DataOpen = TRUE;

    Status = Iperf3UdpRecv (&UdpData, (UINT8 *)&ConnectReply, sizeof (ConnectReply), &ActualLen, &UdpClientAddr, &UdpClientPort, 10);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to receive UDP connect message: %r\n", Status);
      goto Cleanup;
    }

    ConnectReply = IPERF3_UDP_CONNECT_REPLY;
    Status       = Iperf3UdpSend (&UdpData, (UINT8 *)&ConnectReply, sizeof (ConnectReply), &UdpClientAddr, UdpClientPort);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to send UDP connect reply: %r\n", Status);
      goto Cleanup;
    }
  } else {
    Status = Iperf3TcpAcceptBlocking (Listener, &TcpData, 10);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: accept (data stream) failed: %r\n", Status);
      goto Cleanup;
    }

    DataOpen = TRUE;

    Status = Iperf3TcpRecv (&TcpData, (UINT8 *)DataCookie, IPERF3_COOKIE_SIZE);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to read data-stream cookie: %r\n", Status);
      goto Cleanup;
    }

    if (CompareMem (ControlCookie, DataCookie, IPERF3_COOKIE_SIZE) != 0) {
      Print (L"iperf3: data-stream cookie mismatch (unsolicited connection?)\n");
      Status = EFI_ACCESS_DENIED;
      goto Cleanup;
    }
  }

  Status = SendState (&Control, IPERF3_TEST_START);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send TEST_START: %r\n", Status);
    goto Cleanup;
  }

  Status = SendState (&Control, IPERF3_TEST_RUNNING);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send TEST_RUNNING: %r\n", Status);
    goto Cleanup;
  }

  if (Udp) {
    if (Reverse) {
      Print (L"iperf3: sending UDP (reverse mode)...\n");
      Status = SendUdpDataUntilTestEnd (&Control, &UdpData, &UdpClientAddr, UdpClientPort, Duration, &BytesTransferred, &EndMs, &Packets);
    } else {
      Print (L"iperf3: receiving UDP...\n");
      Status = ReceiveUdpDataUntilTestEnd (&Control, &UdpData, &BytesTransferred, &EndMs, &JitterState, &Packets, &Lost);
      JitterUs = (UINT32)JitterState.JitterUs;
    }
  } else {
    if (Reverse) {
      Print (L"iperf3: sending (reverse mode)...\n");
      Status = SendDataUntilTestEnd (&Control, &TcpData, Duration, &BytesTransferred, &EndMs);
    } else {
      Print (L"iperf3: receiving...\n");
      Status = ReceiveDataUntilTestEnd (&Control, &TcpData, &BytesTransferred, &EndMs);
    }
  }

  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = SendState (&Control, IPERF3_EXCHANGE_RESULTS);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send EXCHANGE_RESULTS: %r\n", Status);
    goto Cleanup;
  }

  //
  // Reference order for role=='s' (iperf_exchange_results()): read the
  // client's results first, then send ours.
  //
  Status = Iperf3RecvAndDrainJson (&Control, NULL, 0);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to read client results: %r\n", Status);
    goto Cleanup;
  }

  JsonLen = Iperf3BuildResultsJson (JsonBuf, sizeof (JsonBuf), BytesTransferred, 0, EndMs, JitterUs, Packets, Lost);
  Status  = Iperf3SendJson (&Control, JsonBuf, JsonLen);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send results: %r\n", Status);
    goto Cleanup;
  }

  Status = SendState (&Control, IPERF3_DISPLAY_RESULTS);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send DISPLAY_RESULTS: %r\n", Status);
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_IPERF_DONE)) {
    //
    // Not fatal to the result we already have -- just means the
    // client didn't say goodbye the way we expected.
    //
    Print (L"iperf3: warning: expected IPERF_DONE, got state %d (%r)\n", State, Status);
  }

  {
    UINT64  Mbps10x;

    if (EndMs == 0) {
      Mbps10x = 0;
    } else {
      // Mbps*10 = bytes*80 / (EndMs*1000); EndMs is milliseconds. See the
      // matching computation and derivation in Iperf3Client.c.
      Mbps10x = DivU64x64Remainder (MultU64x32 (BytesTransferred, 80), MultU64x32 (EndMs, 1000), NULL);
    }

    Print (
      L"iperf3: done. %Ld bytes in %Ld.%Ld sec  =  %Ld.%Ld Mbps\n",
      BytesTransferred,
      DivU64x32 (EndMs, 1000),
      DivU64x32 (EndMs, 100) % 10,
      DivU64x32 (Mbps10x, 10),
      Mbps10x % 10
      );
  }

  Status = EFI_SUCCESS;

Cleanup:
  if (DataOpen) {
    if (Udp) {
      Iperf3UdpClose (&UdpData);
    } else {
      Iperf3TcpClose (&TcpData);
    }
  }

  if (ControlOpen) {
    Iperf3TcpClose (&Control);
  }

  return Status;
}

EFI_STATUS
Iperf3RunServer (
  IN UINT16  Port
  )
{
  EFI_STATUS       Status;
  EFI_HANDLE       NicHandle;
  IPERF3_TCP_CONN  Listener;

  Status = Iperf3FindTcp4Nic (&NicHandle);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: no TCP4-capable NIC found: %r\n", Status);
    return Status;
  }

  Status = Iperf3TcpOpenPassive (NicHandle, Port, &Listener);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to listen on port %d: %r\n", Port, Status);
    return Status;
  }

  Print (L"iperf3: server listening on 0.0.0.0:%d (Ctrl+C / reset to stop)\n", Port);

  //
  // Serve tests forever, one at a time, matching the reference server's
  // persistent accept loop -- just without concurrent-client support
  // (v1 scope: a second client attempting to connect while a test is
  // in progress will simply block in Accept() behind the current one,
  // there's no explicit ACCESS_DENIED-while-busy handling here).
  //
  while (TRUE) {
    ServeOneTest (&Listener, Port);
  }
}
