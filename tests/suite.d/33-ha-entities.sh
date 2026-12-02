# Home Assistant entities on the Hub (ha_bridge.c): catalog, the "homeassistant" device and the
# ha_command / ha_command_result round trip, as a unit (fake WebSocket, AddressSanitizer) and on
# the host test daemon (sourced by tests/run_mock_suite.sh)
build_test -Wall -Wextra -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$REPO_ROOT/payload/source" \
    -o "$BUILD_DIR/test_ha_bridge" "$SCRIPT_DIR/test_ha_bridge.c" "$REPO_ROOT/payload/source/ha_bridge.c" \
    "$REPO_ROOT/payload/source/cJSON.c" -lpthread -lm && "$BUILD_DIR/test_ha_bridge"
python3 "$SCRIPT_DIR/test_ha_entities_api.py"
python3 "$SCRIPT_DIR/test_ha_icon_png.py"
