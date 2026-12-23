# What the processor of rv32_soc.v runs for ever: random words, their CRC, a sort, the CRC again, a
# matrix product with multiplication in software, a few characters to the UART, a look at the timer.
# Assembled by tools/digital_rtl.py.
start:  lui   sp, 0x4            # the stack: the top of 16 KB
        lui   s11, 0x80000       # the devices
        lui   s0, 0x12345
        addi  s0, s0, 0x678      # the random numbers
        li    s10, 0             # rounds
round:  li    a0, 0x1000         # 64 random words
        li    a1, 64
        jal   ra, fill
        li    a0, 0x1000
        li    a1, 256
        jal   ra, crc
        sw    a0, 12(s11)
        li    a0, 0x1000
        li    a1, 64
        jal   ra, sort
        li    a0, 0x1000
        li    a1, 64
        jal   ra, check
        sw    a0, 12(s11)
        li    a0, 0x1000
        li    a1, 256
        jal   ra, crc
        sw    a0, 12(s11)
        jal   ra, puthex
        li    a0, 0x1000         # an 8 x 8 matrix of its first words times the next ones
        li    a1, 0x1080
        li    a2, 0x1200
        jal   ra, matmul
        li    a0, 0x1200
        li    a1, 256
        jal   ra, crc
        sw    a0, 12(s11)
        lw    t0, 8(s11)         # the timer
        beq   t0, zero, notime
        lw    t1, 4(s11)
        addi  t1, t1, 500
        sw    t1, 4(s11)
        sw    t1, 12(s11)
notime: addi  s10, s10, 1
        sw    s10, 12(s11)
        j     round

# a1 words at a0: xorshift
fill:   slli  t0, s0, 13
        xor   s0, s0, t0
        srli  t0, s0, 17
        xor   s0, s0, t0
        slli  t0, s0, 5
        xor   s0, s0, t0
        sw    s0, 0(a0)
        addi  a0, a0, 4
        addi  a1, a1, -1
        bne   a1, zero, fill
        ret

# CRC-32 of a1 bytes at a0, a bit at a time
crc:    li    t0, -1
        lui   t3, 0xedb88
        addi  t3, t3, 0x320
crc1:   lbu   t1, 0(a0)
        xor   t0, t0, t1
        li    t2, 8
crc2:   andi  t4, t0, 1
        srli  t0, t0, 1
        beq   t4, zero, crc3
        xor   t0, t0, t3
crc3:   addi  t2, t2, -1
        bne   t2, zero, crc2
        addi  a0, a0, 1
        addi  a1, a1, -1
        bne   a1, zero, crc1
        not   a0, t0
        ret

# insertion sort of a1 signed words at a0
sort:   addi  sp, sp, -16
        sw    ra, 12(sp)
        sw    s1, 8(sp)
        slli  a1, a1, 2
        add   a1, a0, a1         # the end
        addi  s1, a0, 4
sort1:  bgeu  s1, a1, sort4
        lw    t0, 0(s1)
        mv    t1, s1
sort2:  bgeu  a0, t1, sort3
        lw    t2, -4(t1)
        bge   t0, t2, sort3
        sw    t2, 0(t1)
        addi  t1, t1, -4
        j     sort2
sort3:  sw    t0, 0(t1)
        addi  s1, s1, 4
        j     sort1
sort4:  lw    s1, 8(sp)
        lw    ra, 12(sp)
        addi  sp, sp, 16
        ret

# how many of a1 words at a0 are out of order
check:  li    t3, 0
        addi  a1, a1, -1
check1: lw    t0, 0(a0)
        lw    t1, 4(a0)
        slt   t2, t1, t0
        add   t3, t3, t2
        addi  a0, a0, 4
        addi  a1, a1, -1
        bne   a1, zero, check1
        addi  a0, t3, 0x55
        ret

# a0 * a1 -> a0
mul:    li    t0, 0
mul1:   andi  t1, a1, 1
        beq   t1, zero, mul2
        add   t0, t0, a0
mul2:   slli  a0, a0, 1
        srli  a1, a1, 1
        bne   a1, zero, mul1
        mv    a0, t0
        ret

# a2[8][8] = a0[8][8] * a1[8][8], sixteen bits of each element of a1
matmul: addi  sp, sp, -48
        sw    ra, 44(sp)
        sw    s1, 40(sp)
        sw    s2, 36(sp)
        sw    s3, 32(sp)
        sw    s4, 28(sp)
        sw    s5, 24(sp)
        sw    s6, 20(sp)
        sw    s7, 16(sp)
        mv    s1, a0
        mv    s2, a1
        mv    s3, a2
        li    s4, 0              # row
mat1:   li    s5, 0              # column
mat2:   li    s6, 0              # term
        li    s7, 0              # sum
mat3:   slli  t0, s4, 5
        slli  t1, s6, 2
        add   t0, t0, t1
        add   t0, t0, s1
        lh    a0, 0(t0)
        slli  t0, s6, 5
        slli  t1, s5, 2
        add   t0, t0, t1
        add   t0, t0, s2
        lhu   a1, 2(t0)
        jal   ra, mul
        add   s7, s7, a0
        addi  s6, s6, 1
        slti  t0, s6, 8
        bne   t0, zero, mat3
        sw    s7, 0(s3)
        addi  s3, s3, 4
        addi  s5, s5, 1
        slti  t0, s5, 8
        bne   t0, zero, mat2
        addi  s4, s4, 1
        slti  t0, s4, 8
        bne   t0, zero, mat1
        lw    ra, 44(sp)
        lw    s1, 40(sp)
        lw    s2, 36(sp)
        lw    s3, 32(sp)
        lw    s4, 28(sp)
        lw    s5, 24(sp)
        lw    s6, 20(sp)
        lw    s7, 16(sp)
        addi  sp, sp, 48
        ret

# a0 in hexadecimal to the UART, whatever fits; through a buffer of bytes
puthex: li    t0, 28
        li    t3, 0x1400
puth1:  srl   t1, a0, t0
        andi  t1, t1, 15
        sltiu t2, t1, 10
        bne   t2, zero, puth2
        addi  t1, t1, 39
puth2:  addi  t1, t1, 48
        sb    t1, 0(t3)
        addi  t3, t3, 1
        addi  t0, t0, -4
        bge   t0, zero, puth1
        li    t3, 0x1400
        li    t0, 8
puth3:  lw    t1, 0(s11)
        andi  t1, t1, 1
        bne   t1, zero, puth4
        lbu   t2, 0(t3)
        sw    t2, 0(s11)
puth4:  addi  t3, t3, 1
        addi  t0, t0, -1
        bne   t0, zero, puth3
        ret
