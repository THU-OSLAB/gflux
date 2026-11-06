# SPDX-License-Identifier: GPL-2.0
# Both kernel families require a self-contained vDSO without dynamic fixups.
quiet_cmd_vdso_check = VDSOCHK $@
      cmd_vdso_check = if $(READELF) -rW $@ | grep -v _NONE | grep -q " R_\w*_"; \
		       then (echo >&2 "$@: dynamic relocations are not supported"; \
			     rm -f $@; /bin/false); fi
