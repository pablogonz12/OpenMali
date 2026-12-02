# SPDX-License-Identifier: MIT
CXX ?= c++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -Werror
BUILD_DIR ?= $(HOME)/.cache/openmali/angle-xcb-hint
PATCH = angle-chromium-6478-xcb-visual.patch

.PHONY: test test-contract test-xcb

$(BUILD_DIR)/test_xcb_visual: test_xcb_visual.cpp
	mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CXXFLAGS) -o "$@" "$<" -lxcb

test-contract:
	python3 test_verify_patch.py
	python3 verify_patch.py $(if $(ANGLE_ROOT),--angle-root "$(ANGLE_ROOT)",)

test-xcb: $(BUILD_DIR)/test_xcb_visual
	@rc=0; "$(BUILD_DIR)/test_xcb_visual" || rc=$$?; \
	  if [ $$rc -eq 77 ]; then echo "SKIP X11 not available"; \
	  elif [ $$rc -ne 0 ]; then exit $$rc; fi

test: test-contract test-xcb
