//@ check: ui
//@ args: --dump=pp --protect-key=VamscTest:k=0011223344556677 --protect-iv=8877665544332211
// IEEE 1364-2005 clause 28: no dump shows text decrypted from an envelope (VA1511).
//~? ERROR VA1511 --dump=pp
module m;
`pragma protect begin_protected
`pragma protect data_keyowner="VamscTest", data_keyname="k", data_method="des-cbc"
`pragma protect encoding=(enctype="base64", bytes=16)
`pragma protect data_block
p5WZP1iDc9NK/xniCa8Efg==
`pragma protect end_protected
endmodule
