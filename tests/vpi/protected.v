//@ check: vpi
//@ run: protected.c
//@ args: --protect-key=VamscTest:vpi-key=0011223344556677 --protect-iv=8877665544332211
// IEEE 1364-2005 26.3.5 and clause 28: an object declared in the cleartext of a decryption
// envelope is protected (vpiIsProtected), its position is the envelope's, and only a
// viewport (28.4.32) lets VPI read or write its value. The data_block is the DES-CBC
// (key 0011223344556677, IV 8877665544332211, PKCS#7), base64, of
//   "  reg hidden_r;\n  reg seen_r;\n  initial begin hidden_r = 1'b1; seen_r = 1'b0; end\n"
module p;
  reg clear_r;
`pragma protect begin_protected
`pragma protect data_keyowner="VamscTest", data_keyname="vpi-key", data_method="des-cbc"
`pragma protect viewport=(object="seen_r", access="read")
`pragma protect encoding=(enctype="base64", line_length=64, bytes=88)
`pragma protect data_block
JpgtdZ+UNg1gQfbKvdtFuVv/wtPjS7dOOqv6jLB89J0JcCt8Xc7ijG56mRl3twPM
RjXxVHOE6rA6o9fd1AmVDrnwXx2PKvtA5xVcS0EWXImMQfimdBY0Ig==
`pragma protect end_protected
  initial clear_r = 1'b1;
endmodule
