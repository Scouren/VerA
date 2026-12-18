//@ stage: pp
//@ args: --protect-key=VamscTest:k=0011223344556677 --protect-iv=8877665544332211
// IEEE 1364-2005 clause 28. A diagnostic inside decrypted text keeps its code but says
// nothing of the text, and points at the envelope; then the envelope rules (VA1500-1509).
module m;
`pragma protect begin_protected
//~? ERROR VA0101
`pragma protect data_keyowner="VamscTest", data_keyname="k", data_method="des-cbc"
`pragma protect encoding=(enctype="base64", bytes=32)
`pragma protect data_block
wirkaPqkhQG8ymSstsqTGXGRdj2rB4CdqJeZDM42BoI=
`pragma protect end_protected
`pragma protect begin_protected
`pragma protect viewport=(object="nothere", access="read")   //~ ERROR VA1508 not declared in this envelope
`pragma protect data_keyowner="VamscTest", data_keyname="k", data_method="des-cbc"
`pragma protect encoding=(enctype="base64", bytes=16)
`pragma protect data_block
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect end_protected
`pragma protect begin_protected
`pragma protect data_keyowner="VamscTest", data_keyname="k", data_method="des-cbc"
`pragma protect digest_method="md5"
`pragma protect encoding=(enctype="base64", bytes=16)
`pragma protect data_block
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect encoding=(enctype="base64", bytes=24)
`pragma protect digest_keyowner="VamscTest", digest_keyname="k", digest_key_method="des-cbc"
`pragma protect digest_block    //~ ERROR VA1505 does not match
1AFuQFFwG1tQr3vs2aZ4ugS0y820YPOg
`pragma protect end_protected
`pragma protect begin_protected
  reg in_clear;                 //~ ERROR VA1506 in clear
`pragma protect data_keyname="nokey", data_method="aes128-cbc"
`pragma protect encoding=(enctype="base64", bytes=4)
`pragma protect data_block      //~ ERROR VA1504 bytes=4
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect data_block      //~ ERROR VA1504 not valid base64
p5W*P1iDc9NK/xniCa8Efg==
`pragma protect encoding=(enctype="base64")
`pragma protect data_block      //~ ERROR VA1501 no key `nokey`
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect data_keyname="k", data_method="aes128-cbc"
`pragma protect data_block      //~ ERROR VA1503 aes128-cbc
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect end_protected
`pragma protect end_protected   //~ ERROR VA1506 without a `begin_protected`
`pragma protect data_method=des //~ ERROR VA1500 takes a string
`pragma protect no_such_keyword //~ ERROR VA1500 not a protect pragma keyword
`pragma protect viewport=(object="m", access="read")   //~ ERROR VA1508 outside any envelope
`pragma protect begin           //~ ERROR VA1509 encryption envelope
  reg would_be_encrypted;
`pragma protect end
`pragma protect runtime_license=(library="x.so", entry="f", feature="g", match=1)   //~ ERROR VA1507 not licensed to run
`pragma protect begin_protected //~ ERROR VA1506 has no end_protected
endmodule                       //~ ERROR VA1506 in clear
