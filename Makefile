.PHONY: help menuconfig

help:
	@echo 'make menuconfig: configure the board and boot profile; builds still use Meson.'
	@echo 'python3 tools/menuconfig.py --help: scripted configuration and build-directory options.'

menuconfig:
	python3 tools/menuconfig.py
