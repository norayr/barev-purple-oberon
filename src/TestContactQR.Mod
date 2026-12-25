MODULE TestContactQR;

(* SPDX-License-Identifier: GPL-3.0-or-later *)

IMPORT QR := BarevContactQR, QRCode, Files, PNG0, Out;

VAR
  checks, failed, i, x, y, at, size, result: LONGINT;
  uri, expected, long: ARRAY 1026 OF CHAR;
  key: ARRAY 65 OF CHAR; address: ARRAY 384 OF CHAR;
  small: RECORD before: CHAR; text: ARRAY 8 OF CHAR; after: CHAR END;
  bytes: Files.Bytes; image: PNG0.Image; code: QRCode.Code; color: CHAR;

PROCEDURE Check(ok: BOOLEAN);
BEGIN
  INC(checks);
  IF ~ok THEN INC(failed); Out.String("Failed contact QR check "); Out.Int(checks, 0); Out.Ln END
END Check;

BEGIN
  COPY("0b50f1e88b450d98bffff0ade310db612e9cc66596fc6f1fbe5e33d8bc8800c6", key);
  COPY("noch@201:af82:9f2f:7809:be0c:360a:1587:6be7", address);
  COPY("barev://contact/v1/noch%40201%3Aaf82%3A9f2f%3A7809%3Abe0c%3A360a%3A1587%3A6be7?port=1337&key=0b50f1e88b450d98bffff0ade310db612e9cc66596fc6f1fbe5e33d8bc8800c6", expected);
  Check(QR.Payload(address, 1337, key, uri)); Check(uri = expected);
  COPY("Alice@AI-E.BAREV.V6.ALT.", address);
  FOR i := 0 TO 63 DO
    IF (key[i] >= "a") & (key[i] <= "f") THEN key[i] := CHR(ORD(key[i]) - 32) END
  END;
  COPY("barev://contact/v1/Alice%40200%3A%3A1?port=65535&key=0b50f1e88b450d98bffff0ade310db612e9cc66596fc6f1fbe5e33d8bc8800c6", expected);
  Check(QR.Payload(address, 65535, key, uri)); Check(uri = expected);
  small.before := "L"; small.after := "R"; COPY("dirty", small.text);
  Check(~QR.Payload(address, 1337, key, small.text));
  Check((small.text[0] = 0X) & (small.before = "L") & (small.after = "R"));
  Check(~QR.Payload(address, 0, key, uri) & (uri[0] = 0X));
  Check(~QR.Payload(address, 65536, key, uri) & (uri[0] = 0X));
  Check(~QR.Payload("bad@::1", 1337, key, uri) & (uri[0] = 0X));
  Check(~QR.Payload("bad name@200::1", 1337, key, uri));
  Check(~QR.Payload("bad@@200::1", 1337, key, uri));
  Check(~QR.Payload(address, 1337, "", uri));
  key[63] := "z"; Check(~QR.Payload(address, 1337, key, uri) & (uri[0] = 0X));
  COPY("0b50f1e88b450d98bffff0ade310db612e9cc66596fc6f1fbe5e33d8bc8800c6", key);
  COPY("Alice@200::1", address); Check(QR.Payload(address, 1444, key, uri));
  Check(QR.Render(uri, bytes, size));
  Check((bytes # NIL) & (size > 8) & (size <= QR.maxPNGBytes));
  IF bytes # NIL THEN
    Check((bytes[0] = 89X) & (bytes[1] = "P") & (bytes[2] = "N") & (bytes[3] = "G"));
    PNG0.DecodeBytes(bytes^, size, 1000000, image, result);
    Check((result = PNG0.ok) & (image # NIL));
    code := QRCode.EncodeText(uri, QRCode.medium); Check(code # NIL);
    IF (image # NIL) & (code # NIL) THEN
      Check((image.width = image.height) &
        (image.width = (code.size + 2 * QR.quietModules) * QR.modulePixels));
      FOR y := 0 TO image.height - 1 DO
        FOR x := 0 TO image.width - 1 DO
          IF QRCode.IsDark(code, x DIV QR.modulePixels - QR.quietModules,
              y DIV QR.modulePixels - QR.quietModules) THEN color := 0X ELSE color := 0FFX END;
          at := (y * image.width + x) * 4;
          Check((image.pix[at] = color) & (image.pix[at + 1] = color) &
            (image.pix[at + 2] = color) & (image.pix[at + 3] = 0FFX))
        END
      END
    END
  END;
  uri[0] := 0X; Check(~QR.Render(uri, bytes, size) & (bytes = NIL) & (size = 0));
  FOR i := 0 TO 1024 DO long[i] := "a" END; long[1025] := 0X;
  Check(~QR.Render(long, bytes, size) & (bytes = NIL) & (size = 0));
  FOR i := 0 TO LEN(address) - 1 DO address[i] := "a" END;
  Check(~QR.Payload(address, 1337, key, uri));
  FOR i := 0 TO LEN(key) - 1 DO key[i] := "a" END;
  Check(~QR.Payload("Alice@200::1", 1337, key, uri));
  Out.String("TestContactQR: "); Out.Int(checks, 0); Out.String(" checks, ");
  Out.Int(failed, 0); Out.String(" failed"); Out.Ln;
  IF failed # 0 THEN HALT(100) END
END TestContactQR.
