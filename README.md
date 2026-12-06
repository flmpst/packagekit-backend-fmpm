# packagekit-backend-fmpm

**FlmpLinux / FMPM v2** 的 PackageKit 后端插件（`libpk_backend_fmpm.so`），供 **KDE Discover** 和 `pkcon` 直接管理 `.flp` 软件包与仓库。

所有包管理调用均通过 **`libfmpm.so`（`fmpm.h` v2 C ABI）** 完成，不直接触碰 SQLite 数据库或 `/var/lib/fmpm` 内部文件。

## 编译与安装

前提：已安装 `fmpm-v2` 产出的 `libfmpm.so`、`fmpm.h`、`fmpm.pc` 以及 `packagekit-glib2` 开发头文件：

```bash
meson setup build --prefix=/usr --buildtype=release
ninja -C build
DESTDIR="$PKGDIR" ninja -C build install
```

在 `/etc/PackageKit/PackageKit.conf` 中启用后端：

```ini
[Daemon]
DefaultBackend=fmpm
```

## 已接入能力
- `refresh-cache`：同步全部已启用仓库（`fmpm_client_sync_repos`）
- `search-name` / `search-details` / `resolve` / `get-details`：查询包名、描述与版本
- `get-repo-list` / `repo-set-data`：查看、添加和移除软件源
- `install-files`：支持在 KDE Discover 中直接双击安装本地 `.flp`（MIME `application/x-flp`）
- `@sre` 离线更新联动：检测到 `has_offline_plan` 或 `needs_reboot` 时自动向 Discover 上报 `PK_RESTART_ENUM_SYSTEM`
