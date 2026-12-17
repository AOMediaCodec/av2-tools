# av2_mux

Mux AV2 elementary bitstreams into MP4/ISOBMFF containers.

## Build

Requires enabling the container tools during CMake configuration:

```bash
cmake -S . -B mybuild -DBUILD_CONTAINER_TOOLS=ON
cmake --build mybuild -j
```

This fetches MPEG's libisomedia reference implementation automatically.

## Usage

```bash
# Mux an AV2 elementary stream into MP4
./av2_mux input.obu -o output.mp4

# Override frame rate
./av2_mux input.obu -o output.mp4 --fps 60

# Force colour metadata when the bitstream has no CI/LCR/OPS color info
./av2_mux input.obu -o output.mp4 --colr-override 1:13:1:0

# In-band configuration: sample entry 'au02' with an 'au2C' box, config OBUs stay in the samples
./av2_mux input.obu -o output.mp4 --inband

# Texture + alpha: signal premultiplied alpha (linear light) with an 'alpx' box
./av2_mux input.obu -o output.mp4 --alpha-mode premult-linear

# Control samples-per-chunk in stsc
./av2_mux input.obu -o output.mp4 --samples-per-chunk 60

# Verbose mode prints every meaningful muxing step
./av2_mux input.obu -o output.mp4 -v
```

See `--help` for the full flag list.

## Alpha (`--alpha-mode`)

`--alpha-mode <straight|premult-nonlinear|premult-linear>` writes an AlphaInformationBox
(`alpx`, ISO/IEC 14496-12 9th edition) as a direct child of every sample entry, right after
`pixi`. The box is 16 bytes: FullBox version 0, flags = premultiplication mode (0 straight,
1 premultiplied in non-linear RGB, 2 premultiplied in linear light, `is_float` clear), then
`opaque_value` and `transparent_value` as 16-bit integers. Without the option no `alpx` is written.

- `pixi` describes only the default layer (the first embedded layer of the first extended layer,
  x0 m0): its colour channels (e.g. channel_idc 2, 3, 4 for 4:2:0). Alpha and further layers are not
  listed; they stay in `av2C` and in the samples. This holds for every stream.
- The alpha layer for `alpx` is the `ALPHA_AUX` layer of the default pair, i.e. the one with the
  same `view_type`, `view_id` and atlas segment id as the texture layer with the smallest
  (xlayer, mlayer).
- `opaque_value` = (1 << BitDepth) - 1 of the alpha layer's sequence header, `transparent_value` = 0.
  This assumes full-range alpha.
- The mode cannot be read from the bitstream yet, so the option is currently the only source.
  Once the AV2 alpha information metadata is defined it should be derived from that metadata
  and the option should only override it.

`av2_mux` exits with an error and writes no file when `--alpha-mode` is given and
- the stream has no alpha layer in the default pair, or
- the alpha layer is limited range, or its range is not signalled (in the LCR colour info or the
  layer's Content Interpretation OBU), or
- the alpha layer has no sequence header.
