BUNDLE = FastTrack24.driver
BIN = $(BUNDLE)/Contents/MacOS/FastTrack24

$(BUNDLE): FastTrack24.c Info.plist
	mkdir -p $(BUNDLE)/Contents/MacOS
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	clang -O2 -Wall -Wextra -arch arm64 -arch x86_64 -mmacosx-version-min=12.0 -bundle -o $(BIN) FastTrack24.c \
	  -framework CoreAudio -framework CoreFoundation -framework IOKit
	codesign --force --sign - $(BUNDLE)
	@touch $(BUNDLE)

clean:
	rm -rf $(BUNDLE) $(TESTHOST)

# Load the plug-in outside coreaudiod and exercise it (claims the card, streams silence).
# The test host lives in ../build: CFBundle will not open a bundle that sits next to the
# executable loading it.
TESTHOST = ../build/testhost

test: $(BUNDLE) $(TESTHOST) ../tools/ftconfig
	$(TESTHOST) $(BUNDLE)
	../tools/ftconfig release

# The streaming code against a simulated card and clock, and the channel layout: no
# hardware, no sound.
sim: simtest.c FastTrack24.c
	mkdir -p ../build
	clang -O2 -Wall -Wno-unused-function -o ../build/simtest simtest.c -framework AudioToolbox -framework CoreAudio -framework CoreFoundation -framework IOKit
	../build/simtest

$(TESTHOST): testhost.c
	mkdir -p ../build
	clang -O2 -Wall -o $@ $< -framework CoreAudio -framework CoreFoundation

../tools/ftconfig:
	$(MAKE) -C ../tools ftconfig
