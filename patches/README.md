# Patches to vendor/scripthook-vi

`vendor/scripthook-vi` is a git submodule: modpapi's engine at `013488c` (v0.6.0), fetched from the public copy
[L7NEG/scripthook-vi](https://github.com/L7NEG/scripthook-vi) because the original can no longer be reached. This repository can't hold changes to it directly. They are kept here instead.

| Patch | Since | What it does |
|---|---|---|
| `vendor-scripthook-vi-native-task.patch` | loader v15.5 | The engine's host forwards ABI 1.9 `script_native_task` and `script_task_is_completed` to the platform (`ScriptHost::NativeTask`), instead of answering "unsupported". The PS5 runtime (`platforms/ps5/runtime/script_ps5.cpp`) implements it. |

Apply after cloning (and after every `git submodule update`):

```sh
git submodule update --init vendor/scripthook-vi
git -C vendor/scripthook-vi apply ../../patches/vendor-scripthook-vi-native-task.patch
```
