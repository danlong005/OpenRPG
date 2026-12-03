**FREE
DCL-S amt PACKED(7:1);
DCL-S cust CHAR(10);
DCL-DS rec QUALIFIED;
  qty ZONED(5:0);
END-DS;
DCL-S result INT(10);
DCL-PR scale INT(10);
  x INT(10) VALUE;
END-PR;

amt = 1234.5;
cust = 'ACME';
rec.qty = 77;
result = scale(56);
EXSR show;
*INLR = *ON;

BEGSR show;
  DSPLY ('RESULT=' + %CHAR(result));
ENDSR;

DCL-PROC scale;
  DCL-PI *N INT(10);
    x INT(10) VALUE;
  END-PI;
  DCL-S loc INT(10);
  loc = 4321;
  RETURN x * 3;
END-PROC;
