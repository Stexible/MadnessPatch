#!/usr/bin/env bash
# Reversible Alice: Madness Returns PXVK drop-in setup for Linux/Wine.
set -euo pipefail

suffix='.madnesspatch-pxvk.bak'
usage() {
  cat <<'EOF'
Usage:
  install-alice-pxvk.sh install GAME_BIN_DIR PXVK_PACKAGE_DIR_OR_ZIP
  install-alice-pxvk.sh restore GAME_BIN_DIR

PXVK_PACKAGE_DIR_OR_ZIP must be an extracted pxvk package or its ZIP, with
game-folder/PhysXLoader.dll, nvcuda.dll and pxvk-nvapi.dll.
The script does not install NVIDIA PhysX System Software or change Wine.
Every changed original is kept beside itself with the suffix
.madnesspatch-pxvk.bak.
EOF
}
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }

[[ $# -ge 2 ]] || { usage; exit 2; }
mode=$1
game_dir=$(realpath -e -- "$2")
[[ -d "$game_dir" ]] || fail "game directory not found: $game_dir"

backup_one() {
  local file=$1
  [[ -e "$file" ]] || return 0
  [[ ! -e "$file$suffix" ]] || fail "backup already exists: $file$suffix (restore first or inspect it)"
}

restore_one() {
  local file=$1
  if [[ -e "$file$suffix" ]]; then
    [[ ! -e "$file" ]] || fail "won't overwrite existing file during restore: $file"
    mv -- "$file$suffix" "$file"
    printf 'restored %s\n' "${file#"$game_dir"/}"
  fi
}

case "$mode" in
  install)
    [[ $# -eq 3 ]] || { usage; exit 2; }
    pxvk_input=$3
    pxvk_temp_dir=""
    if [[ -f "$pxvk_input" ]]; then
      command -v unzip >/dev/null 2>&1 || fail "unzip is required to read the PXVK package zip"
      pxvk_temp_dir=$(mktemp -d)
      unzip -q "$pxvk_input" -d "$pxvk_temp_dir"
      pxvk_dir="$pxvk_temp_dir"
      trap '[[ -z "${pxvk_temp_dir:-}" ]] || rm -rf -- "$pxvk_temp_dir"' EXIT
    else
      pxvk_dir=$(realpath -e -- "$pxvk_input")
    fi
    physx_dir="$game_dir/PhysXLocal"
    [[ -d "$physx_dir" ]] || fail "PhysXLocal directory not found"
    for f in "$game_dir/PhysXCore.dll" "$game_dir/PhysXDevice.dll" "$game_dir/PhysXCooking.dll" "$physx_dir/PhysXLoader.dll"; do
      [[ -f "$f" ]] || fail "required Alice file not found: $f"
    done
    for f in PhysXLoader.dll nvcuda.dll pxvk-nvapi.dll; do
      [[ -f "$pxvk_dir/game-folder/$f" ]] || fail "PXVK package is missing game-folder/$f"
      if [[ "$f" != "PhysXLoader.dll" ]]; then
        [[ ! -e "$physx_dir/$f" ]] || fail "target already exists: $physx_dir/$f"
      fi
    done
    # Validate every backup destination before changing anything.
    for f in "$game_dir/PhysXCore.dll" "$game_dir/PhysXDevice.dll" "$game_dir/PhysXCooking.dll" \
             "$game_dir/cudart.dll" "$game_dir/cudart32_30_9.dll" \
             "$physx_dir/PhysXLoader.dll" "$physx_dir/pxvk.ini"; do
      backup_one "$f"
    done

    changed=()
    rollback() {
      local f
      for f in "${changed[@]}"; do
        if [[ -e "$f$suffix" && ! -e "$f" ]]; then mv -- "$f$suffix" "$f"; fi
      done
      rm -f -- "$physx_dir/PhysXLoader.dll" "$physx_dir/nvcuda.dll" "$physx_dir/pxvk-nvapi.dll" "$physx_dir/pxvk.ini"
    }
    trap rollback ERR INT TERM

    for f in "$game_dir/PhysXCore.dll" "$game_dir/PhysXDevice.dll" "$game_dir/PhysXCooking.dll" \
             "$game_dir/cudart.dll" "$game_dir/cudart32_30_9.dll" "$physx_dir/PhysXLoader.dll"; do
      if [[ -e "$f" ]]; then
        mv -- "$f" "$f$suffix"
        changed+=("$f")
        printf 'backed up %s\n' "${f#"$game_dir"/}"
      fi
    done
    if [[ -e "$physx_dir/pxvk.ini" ]]; then
      mv -- "$physx_dir/pxvk.ini" "$physx_dir/pxvk.ini$suffix"
      changed+=("$physx_dir/pxvk.ini")
    fi

    cp -a -- "$pxvk_dir/game-folder/PhysXLoader.dll" "$physx_dir/PhysXLoader.dll"
    cp -a -- "$pxvk_dir/game-folder/nvcuda.dll" "$physx_dir/nvcuda.dll"
    cp -a -- "$pxvk_dir/game-folder/pxvk-nvapi.dll" "$physx_dir/pxvk-nvapi.dll"
    cat > "$physx_dir/pxvk.ini" <<'EOF'
PXVK_LOG = pxvk.log
PXVK_DEVICE = radeon
EOF
    trap - ERR INT TERM
    printf '\nPXVK staged. Originals are next to their files with %s\n' "$suffix"
    printf 'PXVK log will be written to %s/pxvk.log\n' "$physx_dir"
    printf 'Start Alice normally through Wine. Restore with: %s restore "%s"\n' "$0" "$game_dir"
    ;;

  restore)
    [[ $# -eq 2 ]] || { usage; exit 2; }
    physx_dir="$game_dir/PhysXLocal"
    [[ -d "$physx_dir" ]] || fail "PhysXLocal directory not found"
    [[ -e "$physx_dir/PhysXLoader.dll$suffix" || -e "$game_dir/PhysXCore.dll$suffix" ]] || fail "no PXVK backups found; refusing to remove files"
    rm -f -- "$physx_dir/PhysXLoader.dll" "$physx_dir/nvcuda.dll" "$physx_dir/pxvk-nvapi.dll" "$physx_dir/pxvk.ini" "$physx_dir/pxvk.log"
    for f in "$physx_dir/PhysXLoader.dll" "$physx_dir/pxvk.ini" \
             "$game_dir/PhysXCore.dll" "$game_dir/PhysXDevice.dll" "$game_dir/PhysXCooking.dll" \
             "$game_dir/cudart.dll" "$game_dir/cudart32_30_9.dll"; do
      restore_one "$f"
    done
    printf 'Restore complete.\n'
    ;;
  *) usage; exit 2 ;;
esac
