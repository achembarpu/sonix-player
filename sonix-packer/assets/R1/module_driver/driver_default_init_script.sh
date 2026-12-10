#!/bin/sh

sh utils.sh
sh rmem_manager.sh
sh soc_utils.sh
sh soc_i2c.sh

# Release a stuck data line before the power and fuel gauge drivers probe.
recover_i2c0() (
	[ "$(cat /sys/module/soc_i2c/parameters/i2c0_scl 2>/dev/null)" = PA28 ] &&
		[ "$(cat /sys/module/soc_i2c/parameters/i2c0_sda 2>/dev/null)" = PA29 ] || exit 0
	[ -d /sys/bus/i2c/devices/i2c-0 ] && [ -x /usr/bin/sonix_player ] || exit 0
	local_node=
	unload=no
	trap '[ -z "$local_node" ] || { rm -f "$local_node/gpio"; rmdir "$local_node"; }; [ "$unload" = no ] || rmmod soc_gpio' EXIT
	if [ ! -r /sys/class/misc/gpio/dev ]; then
		sh soc_gpio.sh || exit 1
		unload=yes
	fi
	gpio=/dev/gpio
	if [ ! -c "$gpio" ]; then
		IFS=: read -r major minor </sys/class/misc/gpio/dev || exit 1
		local_node=$(mktemp -d /tmp/sonix-i2c0.XXXXXX) || exit 1
		gpio=$local_node/gpio
		mknod -m 600 "$gpio" c "$major" "$minor" || exit 1
	fi
	/usr/bin/sonix_player --recover-r1-i2c0 "$gpio"
)
recover_i2c0 || echo 'R1 I2C0 recovery unavailable; trying the power drivers' >&2

sh i2c_gpio_add.sh
sh axp2101.sh
sh cw2015.sh
sh keyboard_gpio_add.sh
sh soc_pwm.sh
sh pwm_backlight.sh
sh soc_fb.sh
sh soc_aic.sh
sh soc_msc.sh
sh soc_adc.sh
sh lcd_lg35583.sh
sh sa_sound_switch.sh
sh codec_cs43131.sh
sh cst8xx_touch.sh
sh bcm_wlbt_power.sh
sh keyboard_adc_multifunc.sh
sh leds_pwm_add.sh
sh sa_config.sh
sh sa_earpods_adc.sh
sh soc_efuse.sh
sh tcs1421.sh
sh x1600_hiby_r1_sound_card.sh
