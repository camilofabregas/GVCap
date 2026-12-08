# macOS:  brew install libusb ffmpeg pkg-config   &&   make
CXX      ?= c++
PKGS      = libusb-1.0 libavcodec libavutil
CXXFLAGS += -std=c++17 -O2 -Wall -Wno-deprecated-declarations $(shell pkg-config --cflags $(PKGS))
LDLIBS   += $(shell pkg-config --libs $(PKGS)) -lpthread
SRC       = main.cpp gvusb2.cpp huffyuv.cpp ../src/recorder.cpp ../src/avi.cpp ../src/asyncfile.cpp

gvcap-cli: $(SRC) gvusb2.h huffyuv.h
	$(CXX) $(CXXFLAGS) -o $@ $(SRC) $(LDLIBS)

clean:
	rm -f gvcap-cli
