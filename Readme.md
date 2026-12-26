## 32tun

A tiny VPN client for Windows.

### What it does

- Fetches a subscription (base64 or plain text) and understands `vless://`, `vmess://`, `trojan://`, `ss://`.
- Server list with an active selection; duplicates are dropped on re-import.
- System proxy mode: opens a mixed port on `127.0.0.1:2080`, sets it in Internet Settings and restores your previous proxy settings on exit.
- TUN mode: routes all traffic through a virtual adapter named `32tun`, with DNS over HTTPS via the server. Started without admin rights, it asks for elevation and relaunches itself.
- Servers and settings are stored in `%APPDATA%\32tun\config`.

### Building

Needs MSYS2 with mingw64 (g++, make, windres).

```
make            # build/32tun.exe
make release    # build/release/32tun.exe, stripped
```

`sing-box.exe` is not in the repo: drop it into `core/sing-box.exe` and the build copies it next to the exe (`release` also gets `LICENSE`). Version 1.14.x works, the config was written for it.

The `build/release` folder is self-contained and can be copied to another machine.
