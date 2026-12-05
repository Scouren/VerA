# recorded by vera c8a21a5d --emit-rtlil
autoidx 1
module \leaf
  wire width 1 input 1 \a
  wire width 1 output 4 \y
  connect \y \a
end
module \top
  wire width 1 input 1 \i
  wire width 1 output 2 \o
  wire width 1 output 3 \p
  cell \leaf \by_order
    connect \a \i
    connect \y \o
  end
  cell \leaf \by_name
    connect \a \i
    connect \y \p
  end
end
