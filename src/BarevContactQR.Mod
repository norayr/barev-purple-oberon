MODULE BarevContactQR;

(* SPDX-License-Identifier: GPL-3.0-or-later *)

IMPORT Address := BarevAddress, QRCode, Files, PNG0;

CONST
  maxPayloadBytes* = 1024; maxPNGBytes* = 262144;
  modulePixels* = 4; quietModules* = 4;

TYPE Text = ARRAY maxPayloadBytes + 1 OF CHAR;

PROCEDURE Length(text: ARRAY OF CHAR): LONGINT;
  VAR n: LONGINT;
BEGIN
  n := 0;
  WHILE (n < LEN(text)) & (text[n] # 0X) DO INC(n) END;
  RETURN n
END Length;

PROCEDURE Put(ch: CHAR; VAR text: Text; VAR length: LONGINT): BOOLEAN;
BEGIN
  IF length = maxPayloadBytes THEN RETURN FALSE END;
  text[length] := ch; INC(length); text[length] := 0X;
  RETURN TRUE
END Put;

PROCEDURE Append(part: ARRAY OF CHAR; VAR text: Text; VAR length: LONGINT): BOOLEAN;
  VAR i: LONGINT;
BEGIN
  i := 0;
  WHILE (i < LEN(part)) & (part[i] # 0X) DO
    IF ~Put(part[i], text, length) THEN RETURN FALSE END;
    INC(i)
  END;
  RETURN i < LEN(part)
END Append;

PROCEDURE Payload*(address: ARRAY OF CHAR; port: LONGINT; key: ARRAY OF CHAR;
    VAR uri: ARRAY OF CHAR): BOOLEAN;
  VAR numeric: ARRAY Address.maxIdentityBytes OF CHAR; ip: Address.IP;
    buffer: Text; digits: ARRAY 5 OF CHAR; hex: ARRAY 17 OF CHAR;
    i, length, count, value: LONGINT; ch: CHAR;
BEGIN
  IF LEN(uri) = 0 THEN RETURN FALSE END;
  uri[0] := 0X;
  IF ~Address.Port(port) OR (Length(key) # 64) OR (LEN(key) <= 64) OR
      ~Address.Identity(address, numeric, ip) THEN RETURN FALSE END;
  FOR i := 0 TO 63 DO
    ch := key[i];
    IF ~(((ch >= "0") & (ch <= "9")) OR ((ch >= "a") & (ch <= "f")) OR
        ((ch >= "A") & (ch <= "F"))) THEN RETURN FALSE END
  END;
  length := 0; buffer[0] := 0X; COPY("0123456789ABCDEF", hex);
  IF ~Append("barev://contact/v1/", buffer, length) THEN RETURN FALSE END;
  i := 0;
  WHILE numeric[i] # 0X DO
    ch := numeric[i]; value := ORD(ch);
    IF ((ch >= "A") & (ch <= "Z")) OR ((ch >= "a") & (ch <= "z")) OR
        ((ch >= "0") & (ch <= "9")) OR (ch = "-") OR (ch = "_") OR
        (ch = ".") OR (ch = "~") THEN
      IF ~Put(ch, buffer, length) THEN RETURN FALSE END
    ELSE
      IF ~Put("%", buffer, length) OR ~Put(hex[value DIV 16], buffer, length) OR
          ~Put(hex[value MOD 16], buffer, length) THEN RETURN FALSE END
    END;
    INC(i)
  END;
  IF ~Append("?port=", buffer, length) THEN RETURN FALSE END;
  count := 0; value := port;
  REPEAT digits[count] := CHR(ORD("0") + value MOD 10); INC(count); value := value DIV 10 UNTIL value = 0;
  FOR i := count - 1 TO 0 BY -1 DO
    IF ~Put(digits[i], buffer, length) THEN RETURN FALSE END
  END;
  IF ~Append("&key=", buffer, length) THEN RETURN FALSE END;
  FOR i := 0 TO 63 DO
    ch := key[i];
    IF (ch >= "A") & (ch <= "F") THEN ch := CHR(ORD(ch) + 32) END;
    IF ~Put(ch, buffer, length) THEN RETURN FALSE END
  END;
  IF LEN(uri) <= length THEN RETURN FALSE END;
  FOR i := 0 TO length DO uri[i] := buffer[i] END;
  RETURN TRUE
END Payload;

PROCEDURE Render*(VAR payload: ARRAY OF CHAR; VAR bytes: Files.Bytes; VAR size: LONGINT): BOOLEAN;
  VAR code: QRCode.Code; image: PNG0.Image;
    length, edge, x, y, at, result: LONGINT; color: CHAR;
BEGIN
  bytes := NIL; size := 0; length := Length(payload);
  IF (length = 0) OR (length > maxPayloadBytes) OR (length = LEN(payload)) THEN RETURN FALSE END;
  code := QRCode.EncodeBytes(payload, length, QRCode.medium);
  IF code = NIL THEN RETURN FALSE END;
  edge := (code.size + 2 * quietModules) * modulePixels;
  image := PNG0.NewImage(edge, edge);
  IF image = NIL THEN RETURN FALSE END;
  image.alpha := FALSE;
  FOR y := 0 TO edge - 1 DO
    FOR x := 0 TO edge - 1 DO
      IF QRCode.IsDark(code, x DIV modulePixels - quietModules,
          y DIV modulePixels - quietModules) THEN color := 0X ELSE color := 0FFX END;
      at := (y * edge + x) * 4;
      image.pix[at] := color; image.pix[at + 1] := color;
      image.pix[at + 2] := color; image.pix[at + 3] := 0FFX
    END
  END;
  PNG0.EncodeBytes(image, 6, maxPNGBytes, bytes, size, result);
  IF (result # PNG0.ok) OR (bytes = NIL) OR (size <= 0) THEN
    bytes := NIL; size := 0; RETURN FALSE
  END;
  RETURN TRUE
END Render;

END BarevContactQR.
