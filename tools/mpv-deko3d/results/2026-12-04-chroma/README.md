# Spatial chroma regression

The latest Switch screenshot showed full-width blue/brown color bands across
otherwise detailed video. At one representative row, luminance standard
deviation was about 32 code values while both chroma channels varied by less
than 0.1. Subtitle rendering remained sharp.

The old flat-field color tests could not detect lost spatial chroma. The
copy-back/native comparison also shared the same conversion shader, so equal
images did not prove correct color sampling.

A new independent four-quadrant test reproduced **8 failures in 16 samples**
on the Switch. NV12/P010 lost horizontal chroma variation; planar 8/10-bit YUV
lost vertical variation. See [before-results.jsonl](before-results.jsonl).

The fix moves the affine chroma-coordinate calculation from the fragment
shader to a separate vertex varying. Crop, rotation and chroma-siting
corrections remain mathematically equivalent because clip-space w is one.
This avoids the failing fragment-coordinate path under the pinned toolchain.
YUV conversion, HDR conversion, decoder sharing and subtitles are unchanged.

The expanded test now checks both axis assignments and a cropped, rotated,
non-centered chroma gradient across all four formats: **48/48 samples pass**.
The complete Switch run passed **147/147 checks**, including the prior SDR/HDR,
subtitle, native/copy-back, offline-resume and ten playback cases. See
[after-results.jsonl](after-results.jsonl).

Installed production SHA-256:
`d11afd0831166d3c5663541ff4aacf1ec89d27f41951cb6093d25c5ae2d18584`.
The uploaded file was retrieved and hashed for verification. The previous
build is retained on SD as `jellyfin_nx-before-chroma-63bc6178.bak`.
Preferences were not changed.

Full local artifacts, including the original screenshot and both probe NROs,
are in the ignored `build/hardware-tests/2026-12-04-display/` directory.
