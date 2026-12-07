# dts_route.ko for the LG C1 (03.53.45, kernel 4.4.84-229.kcl4tv.6). No kernel tree needed:
# one clang -c, see build.sh (which also runs the offline checks into $(OUT)/verify.txt).
OUT ?= ../build
.PHONY: all module check clean
all: check
module:
	OUT=$(OUT) sh build.sh --no-check
check:
	OUT=$(OUT) sh build.sh
clean:
	rm -f $(OUT)/dts_route.ko $(OUT)/verify.txt
