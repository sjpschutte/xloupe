# xloupe

A small XCB-based screen magnifier for X11.

## Why I wrote this

I wrote this software to help me through a difficult time health-wise.
It made a real difference for me, and I am releasing it in the hope
that it might help someone else as it helped me.

## Features

- Integer magnification
- Quadrant window parking
- Optional source border outline
- Avoids self-capture artifacts
- No dependencies beyond xcb and xcb-image

## Build
```
gcc -O2 -o xloupe xloupe.c -lxcb -lxcb-image
```

## Usage
```
xloupe
```
Left click to close.

## Tip

For convenience, bind `xloupe` to a keyboard shortcut in your window manager,
so it can be activated instantly when needed.

## License

GPL-2.0
