# Display pipeline bring-up (MDP5 + DSI + PHY)

First step of display bring-up: enable the MSM8937 display hardware in
mainline.  The SoC dtsi (`msm8937.dtsi`) already describes the whole
pipeline -- `mdss` (display-subsystem@1a00000, IRQ domain + MDSS GDSC),
`mdp` (display-controller@1a01000, "qcom,msm8937-mdp5"), `mdss_dsi0`
(dsi@1a94000) and `mdss_dsi0_phy` (phy@1a94400, "qcom,dsi-phy-28nm-8937")
-- but every block ships `status = "disabled"`.

## What changed

- **board.dts**: `&mdss`, `&mdss_dsi0`, `&mdss_dsi0_phy` -> `status =
  "okay"`.  The `mdp` node carries no status of its own and follows the
  mdss parent.  dsi1 stays off (the panel hangs off dsi0; mdp's second
  port is skipped by `add_mdp_components` because the remote is
  unavailable).  The dtsi nodes themselves are untouched.
- **config.fragment**: `CONFIG_DRM/DRM_KMS_HELPER/DRM_MSM/DRM_MSM_MDP5/
  DRM_MSM_DSI/DRM_MSM_DSI_28NM_PHY=y`.  defconfig enables MDP5/DSI/PHY/
  MDSS/PANEL but leaves DRM, DRM_KMS_HELPER and DRM_MSM as modules, and
  this image carries no modules.
- **The QCOM_LLCC/QCOM_OCMEM trap**: DRM_MSM carries
  `depends on QCOM_LLCC || QCOM_LLCC=n` (same shape for QCOM_OCMEM,
  QCOM_COMMAND_DB, QCOM_AOSS_QMP, QCOM_SMEM).  The `|| X=n` tail keeps
  the dependency *true* at any value, but with `X=m` the expression
  evaluates to **m**, which caps the tristate at m -- olddefconfig then
  silently demotes DRM_MSM/DRM_KMS_HELPER back to modules even though the
  fragment asks for `=y`.  defconfig ships LLCC/OCMEM as `=m`, so the
  fragment pins them `=y` (the others are already `=y`).  Without this,
  the display drivers are simply not in the Image.

## Verification (mdp-probe.log)

All four blocks probe and bind, with no errors and nothing deferred:

- `msm-mdss`: 1a00000.display-subsystem bound; **mdss_gdsc on** in the
  genpd summary; the driver owns the MDSS IRQ domain.
- `msm_mdp`: 1a01000.display-controller bound; "Adding to iommu group 0"
  (apps_iommu at 1e20000, context 0x15); vsync clock enabled at 19.2 MHz.
- `msm_dsi`: 1a94000.dsi bound (host init: clocks, IRQ).
- `msm_dsi_phy`: 1a94a00.phy bound.

Known warnings, both benign for now:

- `supply vddio/vdda not found, using dummy regulator` on the PHY and DSI
  host -- the dtsi does not name the panel-side rails; the stock t401
  wiring gets sorted with the panel work.
- `No interconnect support may cause display underflows!` -- the mdss node
  has no ICC paths; bandwidth scaling is irrelevant until modeset.

## What is still missing: the panel bridge

There is no `/dev/dri/card0`: `dsi_bind()` calls
`devm_drm_of_get_bridge(port 1, ep 0)`, and `mdss_dsi0_out` has no
`remote-endpoint`, so it returns `-ENODEV` and the component master (mdp5)
never binds.  The DRM card registers only once a panel bridge is attached
to the DSI output.

The panel is *not* initialised at boot in this chain: stock LK logs
"Not able to search the panel" (its lookup table only knows QRD reference
panels), and the 2ndstage turns the PMI8950 WLED4 backlight off.  The
stock t401 DTB carries the full QRD panel table (sim/truly/r69006/hx8394f/
adv7533/...) and the stock kernel identifies + inits the responding panel
at runtime.  Next step: identify the actual panel (boot stock Android once
and read its dmesg), then land a mainline panel bridge (driver or
`panel-dsi-cm`-style node with the t401 init commands) plus the WLED4
backlight.