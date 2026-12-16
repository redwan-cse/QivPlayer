<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Golden `pm list features | sort` Lists (`S3.2`, `#17`)

Each `features_<sku>.txt` file holds the exact sorted output of `adb shell pm list features | sort`
for that vendor SKU (`angle`, `vk11`, `vk12`) on the Wave 3 AOSP 16 image.

- `features_angle.txt` — `androidboot.product.vendor.sku=angle` (zero Vulkan features)
- `features_vk11.txt` — `androidboot.product.vendor.sku=vk11` (Vulkan 1.1 `4198400`, level 0, compute 0)
- `features_vk12.txt` — `androidboot.product.vendor.sku=vk12` (Vulkan 1.2 `4202496`, level 0, compute 0)

Verified live by `qiv_host_tests.exe "[phase7a5][hw][features]"`. Populated from the rebuilt Wave 3
candidate image in Batch 2 before running the final `S3.7` hardware gate.
