Hotdog GMU synchronization backport
==================================

This experimental branch backports patches 1, 2, 3, 5 and 6 of Akhil P Oommen's
2026-10-30 v2 series, "drm/msm: Attach a driver to GMU", onto Linux 7.3.6.
Original authors, author dates and mail trailers are preserved in each commit.

Series: https://lore.kernel.org/r/20261030-gmu-sync-state-fix-v2-0-89d3082d97af@oss.qualcomm.com

Linux 7.3 adaptations:

* Keep msm_gpu_no_components() and the existing AMD Imageon selection instead
  of importing the newer automatic GPU/KMS topology selection. Patch 4 only
  changes that newer selection mechanism and is not required for this base.
* The CX device-link variable is named link in this base, rather than cx_link.
* Use the existing of_device_is_available()/adreno_has_gpu() checks instead of
  the newer msm_gpu_node_present() helper when adding GPU/GMU components.
* Retain the later cleanup opportunities rather than importing patches 7/8,
  which remove an unused callback argument and consolidate probe functions.

The result binds a platform driver to the GMU and initializes it as a DRM
component after the GPU. Devfreq starts after both components bind, and the GPU
is quiesced before GMU teardown. This allows firmware supplier links to observe
successful GMU binding instead of leaving GCC/GPUCC sync_state pending forever.

This does not fix the independent Hotdog vendor-DTBO defect that re-enables
an unused SD controller; that consumer can still block GCC/RPMh synchronization.
It also does not change DSP proxy-domain lifetime or performance requests.

No boot validation or battery-life improvement is claimed by this source file.
