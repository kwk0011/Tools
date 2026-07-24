/** @file
  Thin blocking wrapper around EFI_TCP4_PROTOCOL.

  EFI_TCP4_PROTOCOL is inherently asynchronous: Connect()/Transmit()/
  Receive() queue a token and return immediately, and the caller is
  expected to either wait on the token's event or repeatedly call
  Poll() and inspect CompletionToken.Status. There is no OS scheduler
  driving this in a UEFI application, so every helper here busy-polls:
  it drives Tcp4->Poll() itself in a loop until the token's Status
  field stops reading EFI_NOT_READY (the value we seed it with before
  queuing the operation).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"
#include <Protocol/ServiceBinding.h>

STATIC
EFI_STATUS
WaitForCompletion (
  IN EFI_TCP4_PROTOCOL          *Tcp4,
  IN EFI_TCP4_COMPLETION_TOKEN  *Token,
  IN UINTN                      TimeoutSeconds  // 0 = wait forever
  )
{
  UINTN  Elapsed100Ns;
  UINTN  TimeoutIn100Ns;

  Elapsed100Ns   = 0;
  TimeoutIn100Ns = TimeoutSeconds * 10000000;

  while (Token->Status == EFI_NOT_READY) {
    Tcp4->Poll (Tcp4);

    if (Token->Status != EFI_NOT_READY) {
      break;
    }

    //
    // Poll() is expected to be called back-to-back as fast as possible;
    // a short Stall() just keeps us from spinning at 100% CPU with no
    // other benefit, since there's no other work to interleave.
    //
    gBS->Stall (1000); // 1 ms
    Elapsed100Ns += 10000;

    if (TimeoutSeconds != 0 && Elapsed100Ns >= TimeoutIn100Ns) {
      return EFI_TIMEOUT;
    }
  }

  return Token->Status;
}

EFI_STATUS
Iperf3FindTcp4Nic (
  OUT EFI_HANDLE  *NicHandle
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *HandleBuffer;
  UINTN       HandleCount;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiTcp4ServiceBindingProtocolGuid,
                  NULL,
                  &HandleCount,
                  &HandleBuffer
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (HandleCount == 0) {
    FreePool (HandleBuffer);
    return EFI_NOT_FOUND;
  }

  //
  // v1: take the first NIC that offers TCP4. A multi-NIC system would
  // need a way to disambiguate (e.g. by MAC or a CLI flag); out of
  // scope for the single-stream client.
  //
  *NicHandle = HandleBuffer[0];
  FreePool (HandleBuffer);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
CreateChildAndOpenTcp4 (
  IN  EFI_HANDLE        NicHandle,
  OUT IPERF3_TCP_CONN   *Conn
  )
{
  EFI_STATUS                    Status;
  EFI_SERVICE_BINDING_PROTOCOL  *ServiceBinding;

  ZeroMem (Conn, sizeof (*Conn));
  Conn->NicHandle = NicHandle;

  Status = gBS->OpenProtocol (
                  NicHandle,
                  &gEfiTcp4ServiceBindingProtocolGuid,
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
                  &gEfiTcp4ProtocolGuid,
                  (VOID **)&Conn->Tcp4,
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
Iperf3TcpOpenActive (
  IN  EFI_HANDLE        NicHandle,
  IN  EFI_IPv4_ADDRESS  *RemoteAddress,
  IN  UINT16            RemotePort,
  OUT IPERF3_TCP_CONN   *Conn
  )
{
  EFI_STATUS             Status;
  EFI_TCP4_CONFIG_DATA   ConfigData;

  Status = CreateChildAndOpenTcp4 (NicHandle, Conn);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&ConfigData, sizeof (ConfigData));
  ConfigData.TypeOfService                   = 0;
  ConfigData.TimeToLive                      = 64;
  ConfigData.AccessPoint.UseDefaultAddress   = TRUE;
  ConfigData.AccessPoint.StationPort         = 0; // ephemeral
  ConfigData.AccessPoint.RemoteAddress       = *RemoteAddress;
  ConfigData.AccessPoint.RemotePort          = RemotePort;
  ConfigData.AccessPoint.ActiveFlag          = TRUE;
  ConfigData.ControlOption                   = NULL;

  Status = Conn->Tcp4->Configure (Conn->Tcp4, &ConfigData);
  if (EFI_ERROR (Status)) {
    Iperf3TcpClose (Conn);
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3TcpOpenPassive (
  IN  EFI_HANDLE       NicHandle,
  IN  UINT16           LocalPort,
  OUT IPERF3_TCP_CONN  *Conn
  )
{
  EFI_STATUS             Status;
  EFI_TCP4_CONFIG_DATA   ConfigData;

  Status = CreateChildAndOpenTcp4 (NicHandle, Conn);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&ConfigData, sizeof (ConfigData));
  ConfigData.TypeOfService                   = 0;
  ConfigData.TimeToLive                      = 64;
  ConfigData.AccessPoint.UseDefaultAddress   = TRUE;
  ConfigData.AccessPoint.StationPort         = LocalPort;
  ConfigData.AccessPoint.ActiveFlag          = FALSE;
  ConfigData.ControlOption                   = NULL;

  Status = Conn->Tcp4->Configure (Conn->Tcp4, &ConfigData);
  if (EFI_ERROR (Status)) {
    Iperf3TcpClose (Conn);
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3TcpConnectBlocking (
  IN IPERF3_TCP_CONN  *Conn,
  IN UINTN            TimeoutSeconds
  )
{
  EFI_STATUS                 Status;
  EFI_TCP4_CONNECTION_TOKEN  Token;

  ZeroMem (&Token, sizeof (Token));
  Token.CompletionToken.Status = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.CompletionToken.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Conn->Tcp4->Connect (Conn->Tcp4, &Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Token.CompletionToken.Event);
    return Status;
  }

  Status = WaitForCompletion (Conn->Tcp4, &Token.CompletionToken, TimeoutSeconds);
  gBS->CloseEvent (Token.CompletionToken.Event);
  return Status;
}

EFI_STATUS
Iperf3TcpAcceptBlocking (
  IN  IPERF3_TCP_CONN  *ListenConn,
  OUT IPERF3_TCP_CONN  *NewConn,
  IN  UINTN            TimeoutSeconds
  )
{
  EFI_STATUS              Status;
  EFI_TCP4_LISTEN_TOKEN   Token;

  ZeroMem (&Token, sizeof (Token));
  Token.CompletionToken.Status = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.CompletionToken.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ListenConn->Tcp4->Accept (ListenConn->Tcp4, &Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Token.CompletionToken.Event);
    return Status;
  }

  Status = WaitForCompletion (ListenConn->Tcp4, &Token.CompletionToken, TimeoutSeconds);
  gBS->CloseEvent (Token.CompletionToken.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Accept() creates a brand new child handle for the connection --
  // ListenConn's own child is untouched and stays in Listen state, so
  // the caller can Accept() again immediately for the next connection
  // (control or data) on the same port.
  //
  ZeroMem (NewConn, sizeof (*NewConn));
  NewConn->NicHandle   = ListenConn->NicHandle;
  NewConn->ChildHandle = Token.NewChildHandle;
  NewConn->HasChild    = TRUE;

  Status = gBS->OpenProtocol (
                  NewConn->ChildHandle,
                  &gEfiTcp4ProtocolGuid,
                  (VOID **)&NewConn->Tcp4,
                  gImageHandle,
                  NULL,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (EFI_ERROR (Status)) {
    Iperf3TcpClose (NewConn);
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Iperf3TcpRecvAsyncStart (
  IN  IPERF3_TCP_CONN     *Conn,
  OUT UINT8               *Buffer,
  IN  UINTN               Length,
  OUT IPERF3_ASYNC_RECV   *Async
  )
{
  EFI_STATUS  Status;

  ZeroMem (Async, sizeof (*Async));

  Async->RxData.DataLength                      = (UINT32)Length;
  Async->RxData.FragmentCount                   = 1;
  Async->RxData.FragmentTable[0].FragmentLength = (UINT32)Length;
  Async->RxData.FragmentTable[0].FragmentBuffer = Buffer;

  Async->Token.Packet.RxData          = &Async->RxData;
  Async->Token.CompletionToken.Status = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Async->Token.CompletionToken.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Async->EventValid = TRUE;

  Status = Conn->Tcp4->Receive (Conn->Tcp4, &Async->Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Async->Token.CompletionToken.Event);
    Async->EventValid = FALSE;
    return Status;
  }

  return EFI_SUCCESS;
}

BOOLEAN
Iperf3TcpRecvAsyncPoll (
  IN  IPERF3_TCP_CONN      *Conn,
  IN OUT IPERF3_ASYNC_RECV *Async,
  OUT UINTN                *ActualLength,
  OUT EFI_STATUS           *CompletionStatus
  )
{
  Conn->Tcp4->Poll (Conn->Tcp4);

  if (Async->Token.CompletionToken.Status == EFI_NOT_READY) {
    return FALSE;
  }

  *CompletionStatus = Async->Token.CompletionToken.Status;
  *ActualLength      = Async->RxData.DataLength;

  if (Async->EventValid) {
    gBS->CloseEvent (Async->Token.CompletionToken.Event);
    Async->EventValid = FALSE;
  }

  return TRUE;
}

VOID
Iperf3TcpRecvAsyncAbort (
  IN     IPERF3_TCP_CONN     *Conn,
  IN OUT IPERF3_ASYNC_RECV   *Async
  )
{
  if (Async->EventValid) {
    Conn->Tcp4->Cancel (Conn->Tcp4, &Async->Token.CompletionToken);
    gBS->CloseEvent (Async->Token.CompletionToken.Event);
    Async->EventValid = FALSE;
  }
}

EFI_STATUS
Iperf3TcpSend (
  IN IPERF3_TCP_CONN  *Conn,
  IN UINT8            *Buffer,
  IN UINTN            Length
  )
{
  EFI_STATUS               Status;
  EFI_TCP4_IO_TOKEN        Token;
  EFI_TCP4_TRANSMIT_DATA   TxData;

  if (Length == 0) {
    return EFI_SUCCESS;
  }

  ZeroMem (&Token, sizeof (Token));
  ZeroMem (&TxData, sizeof (TxData));

  TxData.Push                          = TRUE;
  TxData.Urgent                        = FALSE;
  TxData.DataLength                    = (UINT32)Length;
  TxData.FragmentCount                 = 1;
  TxData.FragmentTable[0].FragmentLength = (UINT32)Length;
  TxData.FragmentTable[0].FragmentBuffer = Buffer;

  Token.Packet.TxData           = &TxData;
  Token.CompletionToken.Status  = EFI_NOT_READY;

  Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.CompletionToken.Event);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Conn->Tcp4->Transmit (Conn->Tcp4, &Token);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (Token.CompletionToken.Event);
    return Status;
  }

  Status = WaitForCompletion (Conn->Tcp4, &Token.CompletionToken, 30);
  gBS->CloseEvent (Token.CompletionToken.Event);
  return Status;
}

EFI_STATUS
Iperf3TcpRecv (
  IN  IPERF3_TCP_CONN  *Conn,
  OUT UINT8            *Buffer,
  IN  UINTN            Length
  )
{
  EFI_STATUS              Status;
  EFI_TCP4_IO_TOKEN       Token;
  EFI_TCP4_RECEIVE_DATA   RxData;
  UINTN                   Received;

  Received = 0;

  while (Received < Length) {
    ZeroMem (&Token, sizeof (Token));
    ZeroMem (&RxData, sizeof (RxData));

    RxData.DataLength                      = (UINT32)(Length - Received);
    RxData.FragmentCount                   = 1;
    RxData.FragmentTable[0].FragmentLength = (UINT32)(Length - Received);
    RxData.FragmentTable[0].FragmentBuffer = Buffer + Received;

    Token.Packet.RxData           = &RxData;
    Token.CompletionToken.Status  = EFI_NOT_READY;

    Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &Token.CompletionToken.Event);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = Conn->Tcp4->Receive (Conn->Tcp4, &Token);
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (Token.CompletionToken.Event);
      return Status;
    }

    Status = WaitForCompletion (Conn->Tcp4, &Token.CompletionToken, 30);
    gBS->CloseEvent (Token.CompletionToken.Event);

    if (EFI_ERROR (Status)) {
      return Status;
    }

    //
    // Per the UEFI spec, Receive() completes only once the requested
    // DataLength has been placed in the buffer, or the connection
    // closed/errored (which would have surfaced above as Status !=
    // EFI_SUCCESS). We still treat RxData.DataLength as the actual
    // count defensively, in case a given implementation returns short.
    //
    if (RxData.DataLength == 0) {
      return EFI_CONNECTION_FIN;
    }

    Received += RxData.DataLength;
  }

  return EFI_SUCCESS;
}

VOID
Iperf3TcpClose (
  IN OUT IPERF3_TCP_CONN  *Conn
  )
{
  EFI_STATUS                    Status;
  EFI_SERVICE_BINDING_PROTOCOL  *ServiceBinding;
  EFI_TCP4_CLOSE_TOKEN          CloseToken;

  if (Conn->Tcp4 != NULL) {
    ZeroMem (&CloseToken, sizeof (CloseToken));
    CloseToken.AbortOnClose      = FALSE;
    CloseToken.CompletionToken.Status = EFI_NOT_READY;

    Status = gBS->CreateEvent (0, TPL_CALLBACK, NULL, NULL, &CloseToken.CompletionToken.Event);
    if (!EFI_ERROR (Status)) {
      Status = Conn->Tcp4->Close (Conn->Tcp4, &CloseToken);
      if (!EFI_ERROR (Status)) {
        WaitForCompletion (Conn->Tcp4, &CloseToken.CompletionToken, 5);
      }

      gBS->CloseEvent (CloseToken.CompletionToken.Event);
    }
  }

  if (Conn->HasChild) {
    Status = gBS->OpenProtocol (
                    Conn->NicHandle,
                    &gEfiTcp4ServiceBindingProtocolGuid,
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

  Conn->Tcp4 = NULL;
}
