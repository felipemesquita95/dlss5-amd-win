# windows/configs — tested settings

`rdr2-rx7800xt-present.ini`: Red Dead Redemption 2 (Story Mode only), RX 7800 XT, 2560x1440, the game's FSR 2 set to
Quality and swapped for FSR 4.1. Copy it to the game folder as `dlssnr-amd.ini`.

- NR: `CC_SMALL_FP8_EXPERIMENTAL`, RenoDX processing at Present (on the finished picture, after FSR 4.1)
- network at 0.75 of the picture (1920x1080); Passes (fast) Extrapolation 3.00, Fine 1.00
- Adjust NR's look on: broad lighting smoothed along the motion vectors (120 ms), fine detail not smoothed (hair),
  lighting changes 0.80, halo 0.30; HDR divisor attack 1 stop a second (no sudden lighting jumps)
- frame generation available (`[Ours] FrameGen = 1`), off at start, Insert switches it
- measured: NR ~16.6 ms (network 15.0 + route 1.6), ~30 fps without frame generation
