# Copyright (C) 2020 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=can2udp
PKG_RELEASE:=2.62.5

PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_NAME)
PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/package.mk

define Package/can2udp
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=can2udp/can2lan gateway
  DEPENDS:= +zlib +libpcap
endef

define Package/can2udp/description
  can2udp/can2lan bridge CAN frames to UDP/UDP&TCP and vice versa
endef

define Build/Prepare
	$(CP) ./src/* $(PKG_BUILD_DIR)
endef

ifneq (,$(findstring bananapi,$(CONFIG_TARGET_PROFILE)))
        TARGET_CPPFLAGS+= -DSUNXI_A20
endif

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		$(TARGET_CONFIGURE_OPTS) \
		CFLAGS="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -std=gnu99 -g"
endef

define Package/can2udp/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/can2udp $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/can2lan $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/cs2-core/cs2-core $(1)/usr/bin/cs2-core
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/can2serial $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/clone-cs2-config $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/clone-cs2-trigger $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/clone-ms2-loco $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/cs2ping $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/gb2-update $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lan-schnitte $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/ms2wifi $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/ms2-loco-list $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/read-cs2-ini $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/read_lococard $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/pio-i2c-udp $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/wake-up-c6020 $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/wake-up-links88 $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/xntcpd $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/spitest $(1)/usr/bin/
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_DIR) $(1)/usr/share/can2udp
	$(INSTALL_BIN) ./files/cs2-core.init-common $(1)/usr/share/can2udp/

ifeq (,$(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)))
	$(INSTALL_BIN) ./files/cs2-core.init $(1)/etc/init.d/cs2-core
endif

ifneq (,$(findstring a5-v11,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_BIN) ./files/cs2-core.init_slcan_a5v11 $(1)/etc/init.d/cs2-core
endif

ifneq (,$(findstring banana,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/cs2-core.init_bpi $(1)/etc/init.d/cs2-core
	$(INSTALL_BIN) ./files/maecanserver.init $(1)/etc/init.d/maecanserver
	$(INSTALL_BIN) ./files/s88udp.init $(1)/etc/init.d/s88udp
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/ir-tester $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88udp-bpi $(1)/usr/bin/s88udp
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88test-bpi $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88can $(1)/usr/bin/
	$(INSTALL_DIR) $(1)/root
	$(INSTALL_BIN) ./files/speedup_boot.txt $(1)/root/
endif

ifneq (,$(findstring bananapro,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/maecanserver.init $(1)/etc/init.d/maecanserver
	$(INSTALL_BIN) ./files/s88udp.init_bpipro $(1)/etc/init.d/s88udp
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88udp-bpi $(1)/usr/bin/s88udp
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88test-bpi $(1)/usr/bin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/s88can $(1)/usr/bin/
endif

ifneq (,$(findstring carambola,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_BIN) ./files/cs2-core.init_carambola $(1)/etc/init.d/cs2-core
endif

ifneq (,$(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)))
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_DIR) $(1)/usr/share/can2udp
	$(INSTALL_BIN) ./files/cs2-core.init_srse2_openwrt $(1)/etc/init.d/cs2-core
	$(INSTALL_BIN) ./files/maecanserver.init $(1)/etc/init.d/maecanserver
	$(INSTALL_BIN) ./files/ms2-loco-list.init $(1)/usr/share/can2udp/ms2-loco-list.init
	$(INSTALL_BIN) ./files/wake-up-links88.init $(1)/etc/init.d/wake-up-links88
	$(INSTALL_DIR) $(1)/root
	$(INSTALL_BIN) ./files/no-pic.sh $(1)/root
endif

ifneq (,$(findstring banana,$(CONFIG_TARGET_PROFILE))$(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)))
	$(INSTALL_DIR) $(1)/usr/share/can2udp
	$(INSTALL_BIN) ./files/clone-ms2-loco.init $(1)/usr/share/can2udp/clone-ms2-loco.init
endif

ifneq (,$(findstring onion_omega2p,$(CONFIG_TARGET_PROFILE)))
ifeq (,$(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)))
	$(INSTALL_BIN) ./files/cs2-core.init_srse2_openwrt $(1)/etc/init.d/cs2-core
endif
endif

ifneq (,$(findstring tplink_tl-wr902ac-v3,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_BIN) ./files/cs2-core.init_wr902ac $(1)/etc/init.d/cs2-core
endif

ifneq (,$(findstring wr841,$(CONFIG_TARGET_PROFILE)))
	$(INSTALL_BIN) ./files/cs2-core.init_slcan $(1)/etc/init.d/cs2-core
endif

	$(INSTALL_DIR) $(1)/root
	$(INSTALL_BIN) ./files/addloco.sh $(1)/root
	$(INSTALL_BIN) ./files/can2serial.init $(1)/root
	$(INSTALL_BIN) ./files/lan-schnitte.init $(1)/root/lan-schnitte
	$(INSTALL_BIN) ./files/ir.sh $(1)/root/
	$(INSTALL_BIN) ./files/card-reader.sh $(1)/root/card-reader.sh
#	$(INSTALL_BIN) ./files/clone-ms2-loco.init $(1)/root/clone-ms2-loco
	$(INSTALL_BIN) ./files/pio-i2c-udp.init $(1)/root/pio-i2c-udp
	$(INSTALL_BIN) ./files/wake-up-c6020.init $(1)/root/wake-up-c6020
	$(INSTALL_BIN) ./files/wake-up-links88.init $(1)/root/wake-up-links88
	$(INSTALL_BIN) ./files/scripts/get-icons.sh $(1)/root/get-icons.sh
	$(INSTALL_BIN) ./files/s88udp.init $(1)/root
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) ./files/usb-schnitte.sh $(1)/sbin
	$(INSTALL_DIR) $(1)/www/
	$(INSTALL_DIR) $(1)/usr/share/can2udp/config
	$(CP) ./files/maerklin/config/. $(1)/usr/share/can2udp/config/
	$(INSTALL_BIN) ./files/copy-config-if-missing.sh $(1)/usr/share/can2udp/
	$(INSTALL_DIR) $(1)/www/betatest
	$(INSTALL_DIR) $(1)/betatest
endef

define Package/can2udp/preinst
#!/bin/sh
	install_root="$${IPKG_INSTROOT:-$${PKG_ROOT%/}}"
	old_list="$$install_root/usr/lib/opkg/info/can2udp.list"
	config_dir="$$install_root/www/config"
	if [ -f "$$old_list" ]; then
		if grep -Eq '^/www/config(/|$$)' "$$old_list"; then
			# opkg otherwise removes obsolete package files before postinst.
			if [ -d "$$config_dir" ]; then
				backups=$$(find "$$config_dir" \( -type f -o -type l \) -name '*-opkg.backup' -print) || exit 1
				if [ -n "$$backups" ]; then
					echo "Existing opkg configuration backup; refusing to overwrite: $$backups" >&2
					exit 1
				fi
			fi
			if [ -L "$$old_list" ]; then
				echo "Cannot update symbolic-link package file list: $$old_list" >&2
				exit 1
			fi
			temp=$$(mktemp "$$old_list.XXXXXX") || exit 1
			trap 'rm -f "$$temp"' EXIT
			cp -p "$$old_list" "$$temp" || exit 1
			sed -e '/^\/www\/config\//d' -e '/^\/www\/config$$/d' "$$old_list" > "$$temp" || exit 1
			mv "$$temp" "$$old_list" || exit 1
		else
			status=$$?
			[ "$$status" -eq 1 ] || exit "$$status"
		fi
	fi
endef

define Package/can2udp/disable-legacy-services
	for service in $(if $(findstring banana,$(CONFIG_TARGET_PROFILE))$(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)),clone-ms2-loco) can2lan $(if $(findstring mt76x8,$(CONFIG_TARGET_SUBTARGET)),ms2-loco-list); do \
		if [ -z "$${IPKG_INSTROOT}" ]; then \
			if pids=$$(pidof "$$service"); then \
				if [ "$$service" = can2lan ]; then \
					[ -n "$$pids" ] || { echo "No PID returned for $$service" >&2; exit 1; }; \
					for pid in $$pids; do \
						case "$$pid" in \
							0|*[!0-9]*) echo "Invalid $$service PID: $$pid" >&2; exit 1 ;; \
						esac; \
						kill "$$pid" || { echo "Could not stop $$service PID $$pid" >&2; exit 1; }; \
					done; \
				else \
					/bin/sh "$${IPKG_INSTROOT}/etc/rc.common" "$${IPKG_INSTROOT}/usr/share/can2udp/$$service.init" stop || exit 1; \
				fi; \
			else \
				status=$$?; if [ "$$status" -ne 1 ]; then \
					echo "Could not check $$service process" >&2; exit "$$status"; \
				fi; \
			fi; \
		fi; \
		rm -f "$${IPKG_INSTROOT}"/etc/rc.d/S??"$$service" "$${IPKG_INSTROOT}"/etc/rc.d/K??"$$service" || exit 1; \
	done
endef

define Package/can2udp/enable-cs2-core
	/bin/sh "$${IPKG_INSTROOT}/etc/rc.common" "$${IPKG_INSTROOT}/etc/init.d/cs2-core" enable || exit 1
endef

define Package/can2udp/postinst
	ln -sf /usr/bin/gb2-update $${IPKG_INSTROOT}/usr/bin/ms2-update || exit 1
	config_dir="$${IPKG_INSTROOT}/www/config"; \
	backup_dir="$${IPKG_INSTROOT}/var/lib/can2udp/config-upgrade"; \
	defaults="$${IPKG_INSTROOT}/usr/share/can2udp/config"; \
	copy_config="$${IPKG_INSTROOT}/usr/share/can2udp/copy-config-if-missing.sh"; \
	mkdir -p "$$config_dir" || exit 1; \
	if [ -d "$$backup_dir" ]; then \
		if [ ! -f "$$backup_dir/manifest" ] || [ ! -f "$$backup_dir/ready" ]; then \
			echo "Incomplete configuration upgrade backup: $$backup_dir" >&2; exit 1; \
		fi; \
		while IFS= read -r relative || [ -n "$$relative" ]; do \
			source="$$backup_dir/files/$$relative"; \
			target="$$config_dir/$$relative"; \
			/bin/sh "$$copy_config" "$$source" "$$target" || exit 1; \
		done < "$$backup_dir/manifest"; \
		rm -rf "$$backup_dir" || exit 1; \
	fi; \
	if [ ! -d "$$defaults" ]; then \
		echo "Missing default configuration directory: $$defaults" >&2; exit 1; \
	fi; \
	failed=$$(find "$$defaults" \( -type f -o -type l \) ! -exec sh -c ' \
		source=$$1; target="$$3/$${source#"$$2"/}"; \
		exec /bin/sh "$$4" "$$source" "$$target" \
	' sh {} "$$defaults" "$$config_dir" "$$copy_config" \; -print) || exit 1; \
	if [ -n "$$failed" ]; then \
		echo "Could not install default configuration: $$failed" >&2; exit 1; \
	fi; \
	for link in "$${IPKG_INSTROOT}/www/betatest/cs2" "$${IPKG_INSTROOT}/betatest/cs2"; do \
		if [ -d "$$link" ] && [ ! -L "$$link" ]; then \
			echo "Cannot replace directory with configuration link: $$link" >&2; exit 1; \
		fi; \
		ln -sfn /www/config "$$link" || exit 1; \
	done; \
	if [ -L "$$config_dir/config" ]; then \
		target=$$(readlink "$$config_dir/config") || exit 1; \
		if [ "$$target" = /www/config ]; then \
			rm -f "$$config_dir/config" || exit 1; \
		fi; \
	fi; \
	failed=$$(find "$$config_dir" \( -type d ! -perm -111 ! -exec chmod a+x {} \; -o \
		-type f ! -perm -444 ! -exec chmod a+r {} \; \) -print) || exit 1; \
	if [ -n "$$failed" ]; then \
		echo "Could not update configuration permissions: $$failed" >&2; exit 1; \
	fi
	$(Package/can2udp/disable-legacy-services)
	$(Package/can2udp/enable-cs2-core)
endef

$(eval $(call BuildPackage,can2udp))
