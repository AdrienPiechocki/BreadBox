# rcheevos as a static library for app/services/bb_ra.c.
RA_SRC := deps/rcheevos/src
# rc_validate (authoring checks) is not used and does not build with this compiler.
RA_OBJ := $(patsubst $(RA_SRC)/%.c,build/ra/%.o,$(filter-out %/rc_validate.c,$(wildcard $(RA_SRC)/*.c $(RA_SRC)/*/*.c)))
RA_CFLAGS := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -O2 -ffunction-sections -fdata-sections \
	-D__3DS__ -DRC_NO_THREADS -Ideps/rcheevos/include -I$(RA_SRC) \
	-Isystems/gb/core/libgambatte/libretro-common/include -I$(DEVKITPRO)/libctru/include
build/ra/%.o: $(RA_SRC)/%.c
	@mkdir -p $(dir $@)
	$(DEVKITARM)/bin/arm-none-eabi-gcc $(RA_CFLAGS) -c $< -o $@
build/ra/librcheevos.a: $(RA_OBJ)
	$(DEVKITARM)/bin/arm-none-eabi-ar rcs $@ $^
