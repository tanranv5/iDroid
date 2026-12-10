# GPU Documentation

Engineering notes, root-cause investigations, and driver workaround references for iDroid's
hardware rendering stack (`reims-vgpu`, `metal2vulkan`, `gpu-host`, and Android Vulkan
drivers). For build instructions, architecture overview, and test commands, see
[gpu/README.md](../../gpu/README.md).

## Documents

- [In-place attachment reads (`[[color(n)]]`) on Adreno](in-place-attachment-reads.md) —
  root-cause analysis of the App Library / Today View speckle on Adreno 840 (four stacked
  causes, including the Qualcomm FlexRender single-subpass bug), the four-part fix in
  `gpu/patches/metal2vulkan.patch`, ruled-out alternatives (such as
  `VK_KHR_dynamic_rendering_local_read`), compatibility invariants, and performance notes.
