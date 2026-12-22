//@ args: --run --std=1364-2005 --protect-key=O:k=0123456789abcdef --protect-iv=1234567890abcdef
// IEEE 1364-2005 clause 28. The envelopes were made with openssl (des-cbc, sha1), not with vamsc.
// One directive or several: no difference (28.1); the example of 28.2.1 has no comma after data_block.
module m1;
`pragma protect data_keyowner="O", data_keyname="k", data_method="des-cbc", begin_protected, data_block encoding=(enctype="base64", bytes=56)
29SYTl9egOWFXQi+yhnkANA0R2pKd3hDXnPBT0QHZc8M+tl86lE0ELSOK9to8SqzG0jnfyxaVNY=
`pragma protect end_protected
endmodule
`pragma reset protect
// No digest_* keys given: those of the data (28.4.16 to 28.4.20).
module m2;
`pragma protect data_keyowner="O", data_keyname="k", data_method="des-cbc", digest_method="sha1", begin_protected
`pragma protect encoding=(enctype="base64", bytes=80), data_block
29SYTl9egOWFXQi+yhnkANA0R2pKd3hDeDRjJ0/My3yasi8CDEgBsWeDrs98hJa1dVaIXkc5Y3IIvjyhXI5WGyaS9DqiC1DHqWaRHrUmx4o=
`pragma protect encoding=(enctype="base64", bytes=24), digest_block
RWkwiMPYWWFmOb7yKjMjEDu85Sh6dI0v
`pragma protect end_protected
endmodule
`pragma reset protect
// Several key_blocks: alternatives; a key for one of them is enough (28.4.27.2).
module m3;
`pragma protect begin_protected
`pragma protect key_keyowner="O", key_keyname="other", key_method="des-cbc", encoding=(enctype="base64", bytes=112), key_block
9JX8Ob2ee6aewLcR8WKR5r+pcr28DyxF8nIpliSZA+4m0jHocDCA1z0Ll5aKAKJPiYwkqw/kdpzx3Lq8smu01HOVLzRkqcXftYu7DXC0XrADO2SmK4cacIPljhkC+OiehB1QITnhrkaHatdZb6OYYg==
`pragma protect key_keyowner="O", key_keyname="k", key_method="des-cbc", encoding=(enctype="base64", bytes=112), key_block
CEwlPH76i0/T4ErznDzLTaSqKN9BPsEHqgsbWJHhUlVf85+bl9CzSS9GFfvqVGy6Syd7ciY69NETmwM2I3Ef92t5P82dDnn/VlT3emw2frRovCK0A6/7EV2YXW58u/O1aMkt0rHBrp2gR2UGtW1v5A==
`pragma protect encoding=(enctype="base64", bytes=72), data_block
L5mOn5P8wYVJ4Vw0tdo1gCiv6NSTqtZlRRv60vnBKgGfzXsHB+bumBgEv60KgiZ+HfodnWHMxBbZ0CiG/0aFkjV0Hibm+/fH
`pragma protect end_protected
endmodule
`pragma reset protect
// uuencode with and without `begin <mode> <name>` ... `end`; an envelope that begins where one ends.
module m4;
`pragma protect data_keyowner="O", data_keyname="k", data_method="des-cbc", begin_protected, encoding=(enctype="uuencode"), data_block
begin 644 x
MV]283E]>@.6%70B^RAGD )?[NC9:0TD.<10MBCJ?.S:BKXC^;ZI1:/YL[G6P
K$8R]2!$>ST\8GT._3(%C#Y9,+:HLD!IAQ?NA>&7 ,LX(%41+04K"9]!I"P  
`
end
`pragma protect end_protected, begin_protected, encoding=(enctype="uuencode"), data_block
MV]283E]>@.6%70B^RAGD )?[NC9:0TD.<10MBCJ?.S:BKXC^;ZI1:/YL[G6P
K$8R]2!$>ST\8GT._3(%C#Y9,+:HLD!IAQ?NA>&7 ,LX(%41+04K"9]!I"P  
`
`pragma protect end_protected
endmodule
`pragma reset protect
module top;
  m1 a();
  m2 b();
  m3 c();
  m4 d();
endmodule
