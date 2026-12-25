MODULE ContactQRFixture;

(* SPDX-License-Identifier: GPL-3.0-or-later *)

IMPORT Args, Out, Platform, Files, QR := BarevContactQR;

VAR
  address: ARRAY 384 OF CHAR; key: ARRAY 66 OF CHAR;
  uri: ARRAY 1025 OF CHAR; port, size, i: LONGINT; bytes: Files.Bytes;

BEGIN
  IF Args.argc # 4 THEN Platform.Exit(2) END;
  Args.Get(1, address); Args.GetInt(2, port); Args.Get(3, key);
  IF ~QR.Payload(address, port, key, uri) OR ~QR.Render(uri, bytes, size) THEN Platform.Exit(1) END;
  Out.String(uri); Out.Ln;
  FOR i := 0 TO size - 1 DO Out.Char(bytes[i]) END;
  Out.Flush
END ContactQRFixture.
