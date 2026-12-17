# Faces

Photos with known faces for the soak's face detection and recognition checks (`FACES` in `soak.py`). All are public domain.

- **`apollo11-*.jpg`:** NASA works (US government, public domain), from Wikimedia Commons on 2026-11-01. Each is scaled to at most 1600 px on its long side, saved as JPEG quality 90, metadata dropped.
  - `crew-suits`: NASA S69-31740, `File:Apollo_11_Crew.jpg`.
  - `armstrong`: NASA S69-31741, `File:Neil_Armstrong_pose.jpg`.
  - `business-suits`, `lm-mockup`, `press-conference`, `aldrin`, `collins`, `aldrin-visor`: NASA press photos of the crew on Commons.
- **`curie-portrait.jpg`, `curie-portrait-orientation-6.jpg`:** byte-for-byte copies of `metadata/faces/portrait.jpg` and `portrait-orientation-6.jpg` from `immich-app/test-assets` at `6742055402de1aa48f93d12ded7d18f4057f9d1f` (Commons `File:Portrait_of_Marie_Curie_and_Pierre_Curie.jpg`). The second is stored rotated (EXIF orientation 6). Immich's ML test expects one face in the first, at `[271, 159, 356, 273]` in 840x700.

Measured on the board (Immich v3.3.5, buffalo_l): CPU and NPU find the same faces. The same astronaut is at most 0.489 apart across photos (cosine distance), and different ones at least 0.78; Immich groups faces within 0.5.
