# jcl-devhost-ui

Dear ImGui panels to manage jcl-devrpc devices.

New boards (unadopted nodes nearby, boards on USB to adopt or flash, when jcl-devhost is built with esp-serial-flasher), nearby devices (from their beacon), the selected device's session (adopt, identify, disconnect, retry, automatic reconnect after a restart), configuration tabs (built in: Network with shared or per-device settings and Wi-Fi scan, Stats, Maintenance; your app adds its own tabs and stats rows), and the system panel (id, key, import, shared network settings sent to every device).

Part of the jcl libraries (category: Desktop). Used by [ble-tracking](https://github.com/jeremy-lx-design/ble-tracking).

## API

- `jcl_dhui.h`

## Dependencies

- [jcl-devhost](https://github.com/jeremy-lx-design/jcl-devhost)
- cimgui

jcl libraries don't include their dependencies as submodules: the project
using them adds every jcl library it needs, once, side by side.

## Use

```
git submodule add https://github.com/jeremy-lx-design/jcl-devhost-ui libs/jcl-devhost-ui
```

CMake (desktop): `add_subdirectory(libs/jcl-devhost-ui)` after its dependencies, then link `jcl_devhost_ui`.

## License

MIT, see LICENSE.
