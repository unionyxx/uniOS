SHELL := /bin/dash.elf

VALUE := make-runtime
SOURCE := make-input.txt
TARGET := make-output.txt

# In a scratch directory, run prepare, all, all, newer, all, all.  The two
# repeated all invocations must not rerun the copy recipe.  cp -p gives the
# target the source's explicit timestamp, so the checks need no sleeps or
# dependence on the guest clock.
.PHONY: all prepare newer
all: $(TARGET)

prepare:
	/bin/echo "$(VALUE)" > "$(SOURCE)"
	/bin/echo stale > "$(TARGET)"
	/bin/touch -t 200001010000.00 "$(TARGET)"
	/bin/touch -t 200101010000.00 "$(SOURCE)"

newer:
	/bin/echo "$(VALUE)-rebuilt" > "$(SOURCE)"
	/bin/touch -t 200201010000.00 "$(SOURCE)"

$(TARGET): $(SOURCE)
	/bin/echo "recipe-$(VALUE)-$<-$@"
	/bin/cp -p "$<" "$@"
