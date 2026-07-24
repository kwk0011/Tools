/** @file
  Thin blocking (and async) wrapper around EFI_UDP4_PROTOCOL, mirroring
  NetTcp4.c's approach: queue a token, then busy-poll Poll() until the
  token's Status field (seeded to EFI_NOT_READY) changes.

  One UEFI-specific wrinkle vs NetTcp4.c: per the spec, EFI_UDP4_PROTOCOL
  Configure() returns EFI_ALREADY_STARTED if called again on an instance
  that's already configured -- unlike a BSD UDP socket, you can't
  reconfigure a "connected" UDP4 instance's peer on the fly. That's why
  the server side here (Iperf3UdpOpenUnconnected()) never tries to
  "connect" to the client it learns about from the first datagram: it
  just keeps RemoteAddress at 0.0.0.0 (accept from anyone) and passes an
  explicit destination on every Transmit() instead (see Iperf3UdpSend()).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"
#include <Protocol/ServiceBinding.h>

STATIC
EFI_STATUS
WaitForUdpCompletion (
  IN EFI_UDP4_PROTOCOL          *Udp4,
  IN EFI_UDP4_COMPLETION_TOKEN  *Token,
  IN UINTN                      TimeoutSeconds  // 0 = wait forever
  )
{
  UINTN  Elapsed100Ns;
  UINTN  TimeoutIn100Ns;

  Elapsed100Ns   = 0;
  TimeoutIn100Ns = TimeoutSeconds * 10000000;

  while (Token->Status == EFI_NOT_READY) {
    Udp4->Poll (Udp4);

    if (Token->Status != EFI_NOT_READY) {
      break;
    }

    gBS->Stall (1000); // 1 ms
    Elapsed100Ns += 10000;

    if (TimeoutSeconds != 0 && Elapsed100Ns >= TimeoutIn100Ns) {
      return EFI_TIMEOUT;
    }
  }

  return Token->Status;
}

STATIC
EFI_STATUS
CreateChildAndOpenUdp4 (
  IN  EFI_HANDLE       NicHandle,
  OUT IPERF3_UDP_CONN  *Conn
  )
{
  EFI_STATUS                    Status;
  EFI_SERVICE_BINDING_PROTOCOL  *ServiceBinding;

  ZeroMem (Conn, sizeof (*Conn));
  Conn->NicHandle = NicHandle;

  Status = gBS->OpenProtocol (
                  NicHandle,
                  &gEfiUdp4ServiceBindingProtocolGuid,
                  (VOID **)&ServiceBinding,
                  gImageHandle,
                  NULL,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ServiceBinding->CreateChild (ServiceBinding, &Conn->ChildHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Conn->HasChild = TRUE;

  Status = gBS->OpenProtocol (
                  Conn->ChildHandle,
                  &gEfiUdp4ProtocolGuid,
                  (VOID **)&Conn->Udp4,
                  gImageHandle,
                  NULL,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (EFI_ERROR (Status)) {
    ServiceBinding->DestroyChild (ServiceBinding, Conn->ChildHandle);
    Conn->HasChild = FALSE;
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3UdpOpenConnected (
  IN  EFI_HANDLE        NicHandle,
  IN  EFI_IPv4_ADDRESS  *RemoteAddress,
  IN  UINT16            RemotePort,
  OUT IPERF3_UDP_CONN   *Conn
  )
{
  EFI_STATUS             Status;
  EFI_UDP4_CONFIG_DATA   ConfigData;

  Status = CreateChildAndOpenUdp4 (NicHandle, Conn);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&ConfigData, sizeof (ConfigData));
  ConfigData.AcceptBroadcast    = FALSE;
  ConfigData.AcceptPromiscuous  = FALSE;
  ConfigData.AcceptAnyPort      = FALSE;
  ConfigData.AllowDuplicatePort = FALSE;
  ConfigData.TypeOfService      = 0;
  ConfigData.TimeToLive         = 64;
  ConfigData.DoNotFragment      = FALSE;
  ConfigData.ReceiveTimeout     = 0;
  ConfigData.TransmitTimeout    = 0;
  ConfigData.UseDefaultAddress  = TRUE;
  ConfigData.StationPort        = 0; // ephemeral
  ConfigData.RemoteAddress      = *RemoteAddress;
  ConfigData.RemotePort         = RemotePort;

  Status = Conn->Udp4->Configure (Conn->Udp4, &ConfigData);
  if (EFI_ERROR (Status)) {
    Iperf3UdpClose (Conn);
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3UdpOpenUnconnected (
  IN  EFI_HANDLE       NicHandle,
  IN  UINT16           LocalPort,
  OUT IPERF3_UDP_CONN  *Conn
  )
{
  EFI_STATUS             Status;
  EFI_UDP4_CONFIG_DATA   ConfigData;

  Status = CreateChildAndOpenUdp4 (NicHandle, Conn);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&ConfigData, sizeof (ConfigData));
  ConfigData.AcceptBroadcast    = FALSE;
  ConfigData.AcceptPromiscuous  = FALSE;
  ConfigData.AcceptAnyPort      = FALSE;
  ConfigData.AllowDuplicatePort = FALSE;
  ConfigData.TypeOfService      = 0;
  ConfigData.TimeToLive         = 64;
  ConfigData.DoNotFragment      = FALSE;
  ConfigData.ReceiveTimeout     = 0;
  ConfigData.TransmitTimeout    = 0;
  ConfigData.UseDefaultAddress  = TRUE;
  ConfigData.StationPort        = LocalPort;
  // RemoteAddress left at 0.0.0.0 / RemotePort 0: accept from anyone.

  Status = Conn->Udp4->Configure (Conn->Udp4, &ConfigData);
  if (EFI_ERROR (Status)) {
    Iperf3UdpClose (Conn);
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3UdpSend (
  IN IPERF3_UDP_CONN   *Conn,
  IN UINT8             *Buffer,
  IN UINTN             Length,
  IN EFI_IPv4_ADDRESS  *DestAddr  OPTIONAL,
  IN UINT16            DestPort
  )
{
  EFI_STATUS               Status;
  EFI_UDP4_COMPLETION_TOKEN Token;
  EFI_UDP4_TRANSMIT_DATA    TxData;
  EFI_UDP4_SESSION_DATA     Session;

  ZeroMem (&Token, sizeof (Token));
  ZeroMem (&TxData, sizeof (TxData));

  if (DestAddr != NULL) {
    ZeroMem (&Session, sizeof (Session));
    Session.DestinationAddress = *DestAddr;
    Session.DestinationPort    = DestPort;
    TxData.UdpSessionData      = &Session;
  } else {
    TxData.UdpSessionData = NULL; // use the instance's configured RemoteAddress
  }

  TxData.DataLength                      = (UINT32)Length;
  TxData.FragmentCount                   = 1;
  TxData.FragmentTable[0].FragmentLength = (UINT32)Length;
  TxData.FragmentTable[0].FragmentBuffer = Buffer;

  Token.Packet.TxData = &TxData;
  Token.Status         = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Conn->Udp4->Transmit (Conn->Udp4, &Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Token.Event);
    return Status;
  }

  Status = WaitForUdpCompletion (Conn->Udp4, &Token, 30);
  gBS->CloseEvent (Token.Event);
  return Status;
}

EFI_STATUS
Iperf3UdpRecv (
  IN  IPERF3_UDP_CONN   *Conn,
  OUT UINT8             *Buffer,
  IN  UINTN             BufferSize,
  OUT UINTN             *ActualLength,
  OUT EFI_IPv4_ADDRESS  *SrcAddr  OPTIONAL,
  OUT UINT16            *SrcPort  OPTIONAL,
  IN  UINTN             TimeoutSeconds
  )
{
  EFI_STATUS               Status;
  EFI_UDP4_COMPLETION_TOKEN Token;
  EFI_UDP4_RECEIVE_DATA     RxData;
  UINTN                     CopyLen;

  ZeroMem (&Token, sizeof (Token));
  ZeroMem (&RxData, sizeof (RxData));

  Token.Packet.RxData = &RxData;
  Token.Status         = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Conn->Udp4->Receive (Conn->Udp4, &Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Token.Event);
    return Status;
  }

  Status = WaitForUdpCompletion (Conn->Udp4, &Token, TimeoutSeconds);
  gBS->CloseEvent (Token.Event);

  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // RxData/FragmentTable describe where the driver actually placed the
  // datagram; for a single-fragment token (all we ever post) that's
  // just FragmentTable[0]. Copy out only what the caller's buffer can
  // hold -- shouldn't ever truncate given both sides here agree on
  // IPERF3_DEFAULT_UDP_BLKSIZE, but don't overrun if it somehow did.
  //
  CopyLen = RxData.FragmentTable[0].FragmentLength;
  if (CopyLen > BufferSize) {
    CopyLen = BufferSize;
  }

  CopyMem (Buffer, RxData.FragmentTable[0].FragmentBuffer, CopyLen);
  *ActualLength = CopyLen;

  if (SrcAddr != NULL) {
    *SrcAddr = RxData.UdpSession.SourceAddress;
  }

  if (SrcPort != NULL) {
    *SrcPort = RxData.UdpSession.SourcePort;
  }

  if (RxData.RecycleSignal != NULL) {
    gBS->SignalEvent (RxData.RecycleSignal);
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3UdpRecvAsyncStart (
  IN  IPERF3_UDP_CONN        *Conn,
  OUT UINT8                  *Buffer,
  IN  UINTN                  BufferSize,
  OUT IPERF3_UDP_ASYNC_RECV  *Async
  )
{
  EFI_STATUS  Status;

  ZeroMem (Async, sizeof (*Async));

  Async->OutBuffer     = Buffer;
  Async->OutBufferSize = BufferSize;

  Async->Token.Packet.RxData = &Async->RxData;
  Async->Token.Status         = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Async->Token.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Async->EventValid = TRUE;

  Status = Conn->Udp4->Receive (Conn->Udp4, &Async->Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Async->Token.Event);
    Async->EventValid = FALSE;
    return Status;
  }

  return EFI_SUCCESS;
}

BOOLEAN
Iperf3UdpRecvAsyncPoll (
  IN  IPERF3_UDP_CONN         *Conn,
  IN OUT IPERF3_UDP_ASYNC_RECV *Async,
  OUT UINTN                   *ActualLength,
  OUT EFI_IPv4_ADDRESS        *SrcAddr  OPTIONAL,
  OUT UINT16                  *SrcPort  OPTIONAL,
  OUT EFI_STATUS              *CompletionStatus
  )
{
  UINTN  CopyLen;

  Conn->Udp4->Poll (Conn->Udp4);

  if (Async->Token.Status == EFI_NOT_READY) {
    return FALSE;
  }

  *CompletionStatus = Async->Token.Status;

  if (!EFI_ERROR (Async->Token.Status)) {
    CopyLen = Async->RxData.FragmentTable[0].FragmentLength;
    if (CopyLen > Async->OutBufferSize) {
      CopyLen = Async->OutBufferSize;
    }

    CopyMem (Async->OutBuffer, Async->RxData.FragmentTable[0].FragmentBuffer, CopyLen);
    *ActualLength = CopyLen;

    if (SrcAddr != NULL) {
      *SrcAddr = Async->RxData.UdpSession.SourceAddress;
    }

    if (SrcPort != NULL) {
      *SrcPort = Async->RxData.UdpSession.SourcePort;
    }

    if (Async->RxData.RecycleSignal != NULL) {
      gBS->SignalEvent (Async->RxData.RecycleSignal);
    }
  }

  if (Async->EventValid) {
    gBS->CloseEvent (Async->Token.Event);
    Async->EventValid = FALSE;
  }

  return TRUE;
}

VOID
Iperf3UdpRecvAsyncAbort (
  IN     IPERF3_UDP_CONN        *Conn,
  IN OUT IPERF3_UDP_ASYNC_RECV  *Async
  )
{
  if (Async->EventValid) {
    Conn->Udp4->Cancel (Conn->Udp4, &Async->Token);
    gBS->CloseEvent (Async->Token.Event);
    Async->EventValid = FALSE;
  }
}

VOID
Iperf3UdpClose (
  IN OUT IPERF3_UDP_CONN  *Conn
  )
{
  EFI_STATUS                    Status;
  EFI_SERVICE_BINDING_PROTOCOL  *ServiceBinding;

  if (Conn->Udp4 != NULL) {
    Conn->Udp4->Configure (Conn->Udp4, NULL);
  }

  if (Conn->HasChild) {
    Status = gBS->OpenProtocol (
                    Conn->NicHandle,
                    &gEfiUdp4ServiceBindingProtocolGuid,
                    (VOID **)&ServiceBinding,
                    gImageHandle,
                    NULL,
                    EFI_OPEN_PROTOCOL_GET_PROTOCOL
                    );
    if (!EFI_ERROR (Status)) {
      ServiceBinding->DestroyChild (ServiceBinding, Conn->ChildHandle);
    }

    Conn->HasChild = FALSE;
  }

  Conn->Udp4 = NULL;
}
