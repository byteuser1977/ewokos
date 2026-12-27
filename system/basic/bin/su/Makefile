SYS_DIR=../../..
include $(SYS_DIR)/platform/$(ARCH)/make.rule

BUILD_DIR = $(SYS_DIR)/build_$(ARCH)/$(HW)
TARGET_DIR = $(BUILD_DIR)/rootfs

LDFLAGS = -L $(BUILD_DIR)/lib

CFLAGS += -I $(BUILD_DIR)/include -I $(SYS_DIR)/network/libs/utils/include

SU_OBJS = $(ARCH)/su.o

SU = $(TARGET_DIR)/bin/su

$(SU): $(SU_OBJS) \
		$(BUILD_DIR)/lib/libewoksys.a 
	$(LD) -Ttext=100 $(SU_OBJS) -o $(SU) $(LDFLAGS) $(EWOK_LIBC)

clean:
	rm -f $(SU_OBJS)
