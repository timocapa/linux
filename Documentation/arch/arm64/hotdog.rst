OnePlus 7T Pro / SM8150 development port
======================================

This branch integrates the Hotdog hardware port with upstream Linux 7.3.6.
It targets the OnePlus 7T Pro (hotdog, HD191x), tested with an OOS 11 firmware
base and Arch Linux ARM/Phosh. It is not a production-ready phone kernel.

Authorship and history
----------------------

The branch retains the actual Linux 7.3.6 ancestry and the SM8150 mainline
history at ``379d8fe35c7ca685a650bd82fd023af0ea3f0de0``. Robin Snyders'
Hotdog patch series is replayed with its original authors and author dates,
including the patch authored by Nicola Guerrera. The corresponding old and
replayed commit IDs are recorded in ``hotdog-patch-provenance.json``.

The hardware port is then integrated through a merge with the Linux 7.3.6
release. This preserves both histories. The merge resolutions match the
previously built development source; only upstream documentation metadata
omitted from the release tarball is restored. Original source copyrights and
patch sign-offs remain intact. This is a history repair of a private snapshot
workflow, not a claim that the original development used a Git rebase.

Local OOS 11, rescue, charging, NFC and Q6ASM integration fixes follow that
merge. The WCN3990 PMF patch retains Shunsuke Nagashima's original mail author,
date, message and sign-off. The SM8150 Venus changes retain snowf14k3 as author
and explicitly identify the source commit and the 7.3.6 adaptation.

Sources:

* https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/
* https://gitlab.com/sm8150-mainline/linux
* https://github.com/Sr-0w/hotdog-linux-bringup
* https://github.com/snowf14k3/linux/commit/c8421fa2abc7b43a6a83e05ad4b9e51523ef5f02
* https://lore-kernel.gnuweeb.org/linux-wireless/20261016-ath10k-series-v1-send-v1-1-c847697b3558@nagashi.ma/

Build configuration
-------------------

The Hotdog configuration enables ThinLTO and the required F2FS, USB, GPU,
sensor and media support. With the matching Clang/LLVM toolchain::

  make ARCH=arm64 LLVM=1 LLVM_IAS=1 hotdog_defconfig
  make -j"$(nproc)" ARCH=arm64 LLVM=1 LLVM_IAS=1 Image modules \
      qcom/sm8150-oneplus-hotdog.dtb

The trimmed configuration uses the separate ``-hotdog-7.3-trim1`` release
suffix, so its modules do not overwrite the tested test9 modules. The initial
test9 kernel and its replacement Venus modules were built with LLVM 23.1.5.
This is a phone-focused configuration, not a generic ARM64 distribution
configuration. It removes other SoCs, pin/clock/interconnect controllers,
server/PCI Ethernet, unrelated graphics, panels, cameras, audio codecs and
virtual-machine guest hardware. USB host/gadget networking, storage, input,
audio and webcams remain available, alongside normal networking, security,
containers and filesystem support. Hardware that has not yet been fully
validated, including NFC, cameras, popup motor and haptics, remains enabled.

The SM8150 display controller deliberately retains ``CONFIG_SM_DISPCC_8250``:
that driver also matches ``qcom,sm8150-dispcc``. The active display PHY is 10 nm.
Binder IPC (including binderfs), memfd, PSI, namespaces, cgroups, loop devices,
overlayfs and bridge/veth/netfilter networking are retained for Waydroid and
other containers. Binderfs is added to support separate Android Binder device
sets; the existing binder/hwbinder/vndbinder devices remain available. This
preserves kernel prerequisites, not a claim of a completed Waydroid runtime
test. See https://github.com/waydroid/waydroid/tree/main/tools/helpers and
https://docs.waydro.id/debugging/troubleshooting.

The original full test9 configuration remains in the preceding Git revision.
The trimmed configuration is generated with ``savedefconfig``; comparing its
line count with the old full ``.config`` does not measure the hardware removed.

Generate an Android boot image using a compatible initramfs and the Hotdog
boot-header/DTBO contract; an upstream Image by itself is not a flashable boot
partition. Matching modules must be installed before trying that kernel.

Validation and limits
---------------------

The deployed experiment uses the original test9 Image/initramfs, an additive
Venus DT overlay and manually loaded core/decoder modules. The source here
integrates those same driver changes and resource definitions for rebuilding.
The combined rebuilt Image has not been separately boot-tested.

The separate config-trim commit was built with Clang 23.1.5/ThinLTO (Image,
modules and the Hotdog DTB). The expanded config falls from 2,280 built-in
and 735 module selections to 1,697 and 351, respectively. All 108 modules
loaded during the hardware inventory remain buildable. The DTB is byte-identical
to the tested Venus trial DTB, and the Image is 21,867,008 bytes versus
31,189,504 bytes for the original test9 build. These are build/static checks;
the trimmed kernel has not been booted or installed.

On the existing RAM-only test9 trial, V4L2 H.264 Baseline and 1080p H.264 High
with B-frames decode pixel-identically to software. The VA-API frontend also
passes 1080p H.264 and 720p VP9 comparisons. Runtime suspend works after each
session. Encoding is disabled because secure CP_NON_PIXEL/SMMU support has not
been integrated. HEVC/VP8, browser playback and long-session behavior remain
untested. Active-video power optimization is incomplete: the port uses a fixed
interconnect vote and lacks autonomous inter-frame collapse.

The installed test8 boot image remains the tested recovery/default. Cleanup
kept both test8 and the running test9 modules and did not reboot or flash the
phone. Software rescue timers depend on a sufficiently functioning kernel and
cannot guarantee recovery from hard locks.

Device integration and detailed checks:
https://git.timodo.de/linux-op7/hotdog-bringup

VA-API frontend:
https://git.timodo.de/linux-op7/venus-vaapi-driver
