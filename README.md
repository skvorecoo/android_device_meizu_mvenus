# Meizu Lucky 08 · LineageOS 21

Перед сборкой примени два патча из корня исходников LineageOS:

```sh
git -C frameworks/base apply ../../device/meizu/mvenus/patches/frameworks-base-cpu-scaling-empty-boost.patch
git -C packages/modules/Connectivity apply ../../../device/meizu/mvenus/patches/connectivity-cne-callback.patch
```

- **CPU boost:** `CpuScalingPolicyReader` корректно обрабатывает пустой список boost-частот.
- **Qualcomm CNE:** `ConnectivityManager` предотвращает падение системной службы CNE на `mvenus` при снятии незарегистрированного сетевого callback.
