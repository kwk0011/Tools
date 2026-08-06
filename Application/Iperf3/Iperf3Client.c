/** @file
  Single-stream iperf3 client (the "iperf3 -c <host>" default: client is
  the sender / uploads to the server). Supports TCP and UDP data
  connections and -R (reverse) for either.

  Control-flow sequence verified against the reference implementation:
    - iperf_connect() / iperf_client_worker_run() in iperf_client_api.c
    - iperf_handle_message_client()'s state switch, same file
    - iperf_tcp_connect() sending the data-stream cookie, iperf_tcp.c
    - iperf_udp_connect()'s UDP_CONNECT_MSG/REPLY handshake, iperf_udp.c
      (no cookie on the UDP data connection -- iperf3 never sends one
      there, only on TCP data connections)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"

STATIC volatile UINTN  mTickCount = 0;

STATIC
VOID
EFIAPI
OnTimerTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mTickCount++;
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

STATIC
CONST CHAR8 *
StateName (
  IN INT8  State
  )
{
  switch (State) {
    case IPERF3_TEST_START:       return "TEST_START";
    case IPERF3_TEST_RUNNING:     return "TEST_RUNNING";
    case IPERF3_TEST_END:         return "TEST_END";
    case IPERF3_PARAM_EXCHANGE:   return "PARAM_EXCHANGE";
    case IPERF3_CREATE_STREAMS:   return "CREATE_STREAMS";
    case IPERF3_SERVER_TERMINATE: return "SERVER_TERMINATE";
    case IPERF3_EXCHANGE_RESULTS: return "EXCHANGE_RESULTS";
    case IPERF3_DISPLAY_RESULTS:  return "DISPLAY_RESULTS";
    case IPERF3_IPERF_DONE:       return "IPERF_DONE";
    case IPERF3_ACCESS_DENIED:    return "ACCESS_DENIED";
    case IPERF3_SERVER_ERROR:     return "SERVER_ERROR";
    default:                      return "UNKNOWN";
  }
}

EFI_STATUS
Iperf3RunClient (
  IN EFI_IPv4_ADDRESS  *ServerAddress,
  IN UINT16            Port,
  IN UINTN             DurationSeconds,
  IN BOOLEAN           Udp,
  IN BOOLEAN           Reverse
  )
{
  EFI_STATUS            Status;
  EFI_HANDLE            NicHandle;
  IPERF3_TCP_CONN       Control;
  IPERF3_TCP_CONN       TcpData;
  IPERF3_UDP_CONN       UdpData;
  CHAR8                 Cookie[IPERF3_COOKIE_SIZE];
  CHAR8                 JsonBuf[512];
  UINTN                 JsonLen;
  INT8                  State;
  EFI_EVENT             TimerEvent;
  UINTN                 TargetTicks;
  UINT8                 *DataBuffer;
  UINT64                BytesTransferred;
  UINT64                StartMs;
  UINT64                EndMs;
  UINT32                PacketsSent;
  UINT32                PacketsSeen;
  UINT32                Lost;
  IPERF3_JITTER_STATE   Jitter;
  UINTN                 InterPacketDelayUs;
  BOOLEAN               ControlOpen;
  BOOLEAN               DataOpen;

  ControlOpen = FALSE;
  DataOpen    = FALSE;
  DataBuffer  = NULL;
  TimerEvent  = NULL;
  PacketsSent = 0;
  PacketsSeen = 0;
  Lost        = 0;
  ZeroMem (&Jitter, sizeof (Jitter));

  Status = Iperf3FindTcp4Nic (&NicHandle);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: no TCP4-capable NIC found: %r\n", Status);
    return Status;
  }

  //
  // --- Control connection (always TCP) ---
  //
  Status = Iperf3TcpOpenActive (NicHandle, ServerAddress, Port, &Control);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to open control connection: %r\n", Status);
    return Status;
  }

  ControlOpen = TRUE;

  Print (L"iperf3: connecting to %d.%d.%d.%d:%d ...\n",
         ServerAddress->Addr[0], ServerAddress->Addr[1],
         ServerAddress->Addr[2], ServerAddress->Addr[3], Port);

  Status = Iperf3TcpConnectBlocking (&Control, 10);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: control connect failed: %r\n", Status);
    goto Cleanup;
  }

  Iperf3MakeCookie (Cookie);

  Status = Iperf3TcpSend (&Control, (UINT8 *)Cookie, IPERF3_COOKIE_SIZE);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send cookie: %r\n", Status);
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed reading state after cookie: %r\n", Status);
    goto Cleanup;
  }

  if (State != IPERF3_PARAM_EXCHANGE) {
    Print (L"iperf3: server sent %a instead of PARAM_EXCHANGE (busy or refused?)\n", StateName (State));
    Status = EFI_ACCESS_DENIED;
    goto Cleanup;
  }

  JsonLen = Iperf3BuildParamsJson (JsonBuf, sizeof (JsonBuf), DurationSeconds, Udp, Reverse);
  Status  = Iperf3SendJson (&Control, JsonBuf, JsonLen);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send parameters: %r\n", Status);
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_CREATE_STREAMS)) {
    Print (L"iperf3: expected CREATE_STREAMS, got %a (%r)\n", StateName (State), Status);
    Status = EFI_PROTOCOL_ERROR;
    goto Cleanup;
  }

  //
  // --- Data connection (single stream) ---
  //
  if (Udp) {
    UINT32  ConnectMsg;
    UINT32  ConnectReply;
    UINTN   ActualLen;

    Status = Iperf3UdpOpenConnected (NicHandle, ServerAddress, Port, &UdpData);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to open UDP data connection: %r\n", Status);
      goto Cleanup;
    }

    DataOpen = TRUE;

    // No cookie on the UDP data path -- see file header.
    ConnectMsg = IPERF3_UDP_CONNECT_MSG;
    Status     = Iperf3UdpSend (&UdpData, (UINT8 *)&ConnectMsg, sizeof (ConnectMsg), NULL, 0);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to send UDP connect message: %r\n", Status);
      goto Cleanup;
    }

    ConnectReply = 0;
    Status       = Iperf3UdpRecv (&UdpData, (UINT8 *)&ConnectReply, sizeof (ConnectReply), &ActualLen, NULL, NULL, 10);
    if (EFI_ERROR (Status) || (ConnectReply != IPERF3_UDP_CONNECT_REPLY)) {
      Print (L"iperf3: UDP connect handshake failed: %r\n", Status);
      Status = EFI_ERROR (Status) ? Status : EFI_PROTOCOL_ERROR;
      goto Cleanup;
    }
  } else {
    Status = Iperf3TcpOpenActive (NicHandle, ServerAddress, Port, &TcpData);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to open data connection: %r\n", Status);
      goto Cleanup;
    }

    DataOpen = TRUE;

    Status = Iperf3TcpConnectBlocking (&TcpData, 10);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: data connect failed: %r\n", Status);
      goto Cleanup;
    }

    Status = Iperf3TcpSend (&TcpData, (UINT8 *)Cookie, IPERF3_COOKIE_SIZE);
    if (EFI_ERROR (Status)) {
      Print (L"iperf3: failed to send data-stream cookie: %r\n", Status);
      goto Cleanup;
    }
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_TEST_START)) {
    Print (L"iperf3: expected TEST_START, got %a (%r)\n", StateName (State), Status);
    Status = EFI_PROTOCOL_ERROR;
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_TEST_RUNNING)) {
    Print (L"iperf3: expected TEST_RUNNING, got %a (%r)\n", StateName (State), Status);
    Status = EFI_PROTOCOL_ERROR;
    goto Cleanup;
  }

  //
  // --- Data phase: DurationSeconds, direction per -R, protocol per -u ---
  //
  // Elapsed time is tracked in 100ms timer ticks rather than wall-clock
  // reads: SetTimer()'s period is a UEFI-spec-guaranteed 100ns unit, so
  // counting ticks needs no calibration against a real-time clock (see
  // ShellPkg's Ping.c for the more elaborate calibrated-tick approach
  // this deliberately avoids -- overkill for a multi-second test).
  //
  // The client is always the side that owns the wall-clock duration and
  // ultimately sends TEST_END (iperf_run_client()'s done-check runs
  // unconditionally, regardless of test->mode) -- reverse mode only
  // changes which direction the data itself flows on the connection.
  // So unlike the server's reverse-mode send loop, the client doesn't
  // need to watch the control channel for anything here in either
  // direction -- it's always authoritative on when to stop.
  //
  DataBuffer = AllocateZeroPool (Udp ? IPERF3_DEFAULT_UDP_BLKSIZE : IPERF3_DEFAULT_BLKSIZE);
  if (DataBuffer == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Cleanup;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnTimerTick, NULL, &TimerEvent);
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  mTickCount = 0;
  gBS->SetTimer (TimerEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (100));

  TargetTicks      = DurationSeconds * 10;
  BytesTransferred = 0;
  StartMs          = 0;

  // Fixed inter-packet delay for the default UDP_RATE (1 Mbit/s) -- a
  // simple gBS->Stall() token bucket, not the timer-driven pacing with
  // burst support the reference client uses (iperf_create_send_timers()
  // in iperf_client_api.c); adequate for the modest default rate.
  InterPacketDelayUs = (UINTN)DivU64x32 (MultU64x32 (IPERF3_DEFAULT_UDP_BLKSIZE * 8, 1000000), IPERF3_UDP_RATE_BPS);

  Print (
    L"iperf3: running %d-second single-stream %a %a test...\n",
    DurationSeconds,
    Udp ? "UDP" : "TCP",
    Reverse ? "download" : "upload"
    );

  while (mTickCount < TargetTicks) {
    if (Udp) {
      if (Reverse) {
        UINTN       ActualLen;
        UINT32      Sec, Usec, PacketCount;
        UINT32      ArrivalSec, ArrivalUsec;

        Status = Iperf3UdpRecv (&UdpData, DataBuffer, IPERF3_DEFAULT_UDP_BLKSIZE, &ActualLen, NULL, NULL, 1);
        if (Status == EFI_TIMEOUT) {
          continue; // no datagram this second, just recheck the duration
        }

        if (EFI_ERROR (Status)) {
          Print (L"\niperf3: UDP receive failed: %r\n", Status);
          break;
        }

        if (ActualLen < IPERF3_UDP_HDR_SIZE) {
          continue; // runt packet, ignore (shouldn't happen against a real iperf3 server)
        }

        Iperf3UdpParsePacketHeader (DataBuffer, &Sec, &Usec, &PacketCount);
        Iperf3GetTimeSecUsec (&ArrivalSec, &ArrivalUsec);
        Iperf3JitterUpdate (&Jitter, Sec, Usec, ArrivalSec, ArrivalUsec);

        // Forward-gap loss counting only (see file header / Iperf3Server.c
        // for the same simplification on the receive side there).
        if (PacketCount > PacketsSeen + 1) {
          Lost += (PacketCount - 1) - PacketsSeen;
        }

        if (PacketCount > PacketsSeen) {
          PacketsSeen = PacketCount;
        }

        BytesTransferred += ActualLen;
      } else {
        PacketsSent++;

        {
          UINT32  Sec, Usec;

          Iperf3GetTimeSecUsec (&Sec, &Usec);
          Iperf3UdpBuildPacketHeader (DataBuffer, Sec, Usec, PacketsSent);
        }

        Status = Iperf3UdpSend (&UdpData, DataBuffer, IPERF3_DEFAULT_UDP_BLKSIZE, NULL, 0);
        if (EFI_ERROR (Status)) {
          Print (L"\niperf3: UDP send failed: %r\n", Status);
          break;
        }

        BytesTransferred += IPERF3_DEFAULT_UDP_BLKSIZE;
        gBS->Stall (InterPacketDelayUs);
      }
    } else {
      if (Reverse) {
        Status = Iperf3TcpRecv (&TcpData, DataBuffer, IPERF3_DEFAULT_BLKSIZE);
      } else {
        Status = Iperf3TcpSend (&TcpData, DataBuffer, IPERF3_DEFAULT_BLKSIZE);
      }

      if (EFI_ERROR (Status)) {
        Print (L"\niperf3: data %a failed: %r\n", Reverse ? "receive" : "send", Status);
        break;
      }

      BytesTransferred += IPERF3_DEFAULT_BLKSIZE;
    }
  }

  EndMs = mTickCount * 100;
  gBS->SetTimer (TimerEvent, TimerCancel, 0);

  if (EFI_ERROR (Status) && (Status != EFI_TIMEOUT)) {
    goto Cleanup;
  }

  //
  // --- Wind down: TEST_END, results exchange, DISPLAY_RESULTS, IPERF_DONE ---
  //
  Status = SendState (&Control, IPERF3_TEST_END);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send TEST_END: %r\n", Status);
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_EXCHANGE_RESULTS)) {
    Print (L"iperf3: expected EXCHANGE_RESULTS, got %a (%r)\n", StateName (State), Status);
    Status = EFI_PROTOCOL_ERROR;
    goto Cleanup;
  }

  JsonLen = Iperf3BuildResultsJson (
              JsonBuf,
              sizeof (JsonBuf),
              BytesTransferred,
              StartMs,
              EndMs,
              Reverse ? (UINT32)Jitter.JitterUs : 0,
              Udp ? (Reverse ? PacketsSeen : PacketsSent) : 0,
              Reverse ? Lost : 0
              );
  Status = Iperf3SendJson (&Control, JsonBuf, JsonLen);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to send results: %r\n", Status);
    goto Cleanup;
  }

  //
  // Drain the server's results JSON (not parsed in v1 -- see file header)
  // so the control channel stays byte-aligned for the DISPLAY_RESULTS
  // state read that follows.
  //
  Status = Iperf3RecvAndDrainJson (&Control, NULL, 0);
  if (EFI_ERROR (Status)) {
    Print (L"iperf3: failed to read server results: %r\n", Status);
    goto Cleanup;
  }

  Status = RecvState (&Control, &State);
  if (EFI_ERROR (Status) || (State != IPERF3_DISPLAY_RESULTS)) {
    Print (L"iperf3: expected DISPLAY_RESULTS, got %a (%r)\n", StateName (State), Status);
    Status = EFI_PROTOCOL_ERROR;
    goto Cleanup;
  }

  {
    UINT64  Mbps10x; // Mbps * 10, integer math only

    if (EndMs == 0) {
      Mbps10x = 0;
    } else {
      // Mbps = bytes*8 / (sec * 1e6), and sec = EndMs/1000, so
      //   Mbps    = bytes*8 / (EndMs * 1000)
      //   Mbps*10 = bytes*80 / (EndMs * 1000)
      Mbps10x = DivU64x64Remainder (MultU64x32 (BytesTransferred, 80), MultU64x32 (EndMs, 1000), NULL);
    }

    Print (
      L"iperf3: done. %Ld bytes in %Ld.%Ld sec  =  %Ld.%Ld Mbps",
      BytesTransferred,
      DivU64x32 (EndMs, 1000),
      DivU64x32 (EndMs, 100) % 10,
      DivU64x32 (Mbps10x, 10),
      Mbps10x % 10
      );

    if (Udp && Reverse) {
      Print (
        L"  (%u/%u lost, jitter %Ld.%Ld ms)",
        Lost,
        PacketsSeen,
        DivU64x32 (Jitter.JitterUs, 1000),
        DivU64x32 (Jitter.JitterUs, 100) % 10
        );
    }

    Print (L"\n");
  }

  SendState (&Control, IPERF3_IPERF_DONE);
  Status = EFI_SUCCESS;

Cleanup:
  if (TimerEvent != NULL) {
    gBS->CloseEvent (TimerEvent);
  }

  if (DataBuffer != NULL) {
    FreePool (DataBuffer);
  }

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
