//@ check: ui
//@ args: --run --std=1364-2005 --protect-key=O:k=0123456789abcdef --protect-iv=1234567890abcdef
//@ exit: 1
// IEEE 1364-2005 19.10.1: `pragma reset protect` and `pragma resetall` restore the defaults: no key.
`pragma protect data_keyowner="O", data_keyname="k", data_method="des-cbc"
`pragma reset protect
module m_ect;
`pragma protect begin_protected
`pragma protect encoding=(enctype="base64", bytes=40), data_block   //~ ERROR VA1501
29SYTl9egOWFXQi+yhnkAJzaQu0ykcXIkL93PDCRcqoPvvTXiX/c1w==
`pragma protect end_protected
endmodule
`pragma protect data_keyowner="O", data_keyname="k", data_method="des-cbc"
`pragma resetall
module m_all;
`pragma protect begin_protected
`pragma protect encoding=(enctype="base64", bytes=40), data_block   //~ ERROR VA1501
29SYTl9egOWFXQi+yhnkAJzaQu0ykcXIkL93PDCRcqoPvvTXiX/c1w==
`pragma protect end_protected
endmodule
// None of the key_blocks has a key.
module none;
`pragma protect begin_protected
`pragma protect key_keyowner="O", key_keyname="other", key_method="des-cbc", encoding=(enctype="base64", bytes=112), key_block   //~ ERROR VA1501
9JX8Ob2ee6aewLcR8WKR5r+pcr28DyxF8nIpliSZA+4m0jHocDCA1z0Ll5aKAKJPiYwkqw/kdpzx3Lq8smu01HOVLzRkqcXftYu7DXC0XrADO2SmK4cacIPljhkC+OiehB1QITnhrkaHatdZb6OYYg==
`pragma protect key_keyowner="O", key_keyname="another", key_method="des-cbc", encoding=(enctype="base64", bytes=112), key_block   //~ ERROR VA1501
9JX8Ob2ee6aewLcR8WKR5r+pcr28DyxF8nIpliSZA+4m0jHocDCA1z0Ll5aKAKJPiYwkqw/kdpzx3Lq8smu01HOVLzRkqcXftYu7DXC0XrADO2SmK4cacIPljhkC+OiehB1QITnhrkaHatdZb6OYYg==
`pragma protect encoding=(enctype="base64", bytes=40), data_block
L5mOn5P8wYVJ4Vw0tdo1gBRoSPYucJLa/aa++zFPcwnr206+yZwx9g==
`pragma protect end_protected
endmodule
