/** @file
  Entry point and CLI argument parsing for the UEFI iperf3 client.

  Usage: Iperf3.efi -c <server-ipv4> [-p <port>] [-t <seconds>]

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Iperf3.h"

STATIC
BOOLEAN
ParseIpv4 (
  IN  CONST CHAR16     *Str,
  OUT EFI_IPv4_ADDRESS  *Addr
  )
{
  UINTN  Octet[4];
  UINTN  OctetIndex;
  UINTN  Value;
  CONST CHAR16  *Ptr;

  OctetIndex = 0;
  Value      = 0;
  Ptr        = Str;

  while (TRUE) {
    if ((*Ptr >= L'0') && (*Ptr <= L'9')) {
      Value = (Value * 10) + (*Ptr - L'0');
      if (Value > 255) {
        return FALSE;
      }
    } else if ((*Ptr == L'.') || (*Ptr == L'\0')) {
      if (OctetIndex >= 4) {
        return FALSE;
      }

      Octet[OctetIndex++] = Value;
      Value                = 0;

      if (*Ptr == L'\0') {
        break;
      }
    } else {
      return FALSE;
    }

    Ptr++;
  }

  if (OctetIndex != 4) {
    return FALSE;
  }

  Addr->Addr[0] = (UINT8)Octet[0];
  Addr->Addr[1] = (UINT8)Octet[1];
  Addr->Addr[2] = (UINT8)Octet[2];
  Addr->Addr[3] = (UINT8)Octet[3];
  return TRUE;
}

STATIC
VOID
PrintUsage (
  VOID
  )
{
  Print (L"Usage: Iperf3.efi -c <server-ipv4> [-p <port>] [-t <seconds>] [-u] [-R]\n");
  Print (L"       Iperf3.efi -s [-p <port>]\n");
  Print (L"  -c <addr>   run as client, connect to this iperf3 server (upload test)\n");
  Print (L"  -s          run as server (receiver by default), serves one test at a\n");
  Print (L"              time forever; sends/uses UDP instead if the client requests it\n");
  Print (L"  -u          use UDP instead of TCP for the data connection (default rate: 1 Mbps)\n");
  Print (L"  -R          reverse mode: server sends, client receives\n");
  Print (L"  -p <port>   port, client or server (default %d)\n", IPERF3_DEFAULT_PORT);
  Print (L"  -t <secs>   client test duration in seconds (default %d)\n", IPERF3_DEFAULT_DURATION);
  Print (L"\nSingle stream only (v1, no -P). Client and server here are wire-\n");
  Print (L"compatible with a standard iperf3 (-c / -s [-u] [-R]) on the far end.\n");
}

INTN
EFIAPI
ShellAppMain (
  IN UINTN   Argc,
  IN CHAR16  **Argv
  )
{
  EFI_STATUS      Status;
  EFI_IPv4_ADDRESS  ServerAddress;
  UINT16          Port;
  UINTN           Duration;
  UINTN           Index;
  BOOLEAN         HaveServer;
  BOOLEAN         ServerMode;
  BOOLEAN         Reverse;
  BOOLEAN         Udp;

  Port       = IPERF3_DEFAULT_PORT;
  Duration   = IPERF3_DEFAULT_DURATION;
  HaveServer = FALSE;
  ServerMode = FALSE;
  Reverse    = FALSE;
  Udp        = FALSE;
  ZeroMem (&ServerAddress, sizeof (ServerAddress));

  if (Argc < 2) {
    PrintUsage ();
    return 1;
  }

  for (Index = 1; Index < Argc; Index++) {
    if ((StrCmp (Argv[Index], L"-c") == 0) && (Index + 1 < Argc)) {
      if (!ParseIpv4 (Argv[Index + 1], &ServerAddress)) {
        Print (L"iperf3: invalid IPv4 address '%s'\n", Argv[Index + 1]);
        return 1;
      }

      HaveServer = TRUE;
      Index++;
    } else if (StrCmp (Argv[Index], L"-s") == 0) {
      ServerMode = TRUE;
    } else if (StrCmp (Argv[Index], L"-R") == 0) {
      Reverse = TRUE;
    } else if (StrCmp (Argv[Index], L"-u") == 0) {
      Udp = TRUE;
    } else if ((StrCmp (Argv[Index], L"-p") == 0) && (Index + 1 < Argc)) {
      Port = (UINT16)StrDecimalToUintn (Argv[Index + 1]);
      Index++;
    } else if ((StrCmp (Argv[Index], L"-t") == 0) && (Index + 1 < Argc)) {
      Duration = StrDecimalToUintn (Argv[Index + 1]);
      Index++;
    } else if ((StrCmp (Argv[Index], L"-h") == 0) || (StrCmp (Argv[Index], L"--help") == 0)) {
      PrintUsage ();
      return 0;
    } else {
      Print (L"iperf3: unrecognized argument '%s'\n", Argv[Index]);
      PrintUsage ();
      return 1;
    }
  }

  if (ServerMode && HaveServer) {
    Print (L"iperf3: -s and -c are mutually exclusive\n");
    PrintUsage ();
    return 1;
  }

  if (!ServerMode && !HaveServer) {
    Print (L"iperf3: either -c <server-ipv4> or -s is required\n");
    PrintUsage ();
    return 1;
  }

  if (ServerMode && (Reverse || Udp)) {
    Print (L"iperf3: -R/-u are client options; the server matches whatever\n");
    Print (L"        each connecting client requests\n");
    return 1;
  }

  if (ServerMode) {
    Status = Iperf3RunServer (Port);
    return EFI_ERROR (Status) ? 1 : 0;
  }

  if (Duration == 0) {
    Print (L"iperf3: duration must be > 0\n");
    return 1;
  }

  Status = Iperf3RunClient (&ServerAddress, Port, Duration, Udp, Reverse);

  return EFI_ERROR (Status) ? 1 : 0;
}
