> Release Date: 25/12/2026

# What's New? 

## Meow Wheel -
- Clarified root-grant and root-manager exemption logic in the denylist/mount-namespace handling
- Fixed a bug where a single slow app launch could permanently stick the module's status at "crashed"
- Fixed a thread-safety bug in the ReVanced-unmount (RVU) companion logic that could crash the companion under concurrent app launches
Hardened ELF library parsing against malformed or truncated files
- Fixed several IPC reliability issues (dropped error detection on short reads, file-descriptor leaks, a fork-handling bug that could duplicate process execution)
- Fixed an install-script bug that silently skipped the zip-corruption check
- Removed unused/dead code

## Meow Zygisk -
- Improved injection lifecycle: the ptrace monitor now detaches once the zygotes are injected (idle detach)
- Improved daemon IPC and error handling
- Added module unmount support, with a WebUI toggle
- Improved Magisk support and denylist handling
- Added removal of the zn_magisk_compat module
- Improved install-time verification (verify.sh)
- Fixed the module status showing ❌ while idle
- action.sh is now only included in debug builds
- Redesigned WebUI
- Removed debug logging toggle from the WebUI
