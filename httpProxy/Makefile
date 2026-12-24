CXX      = g++
CC       = gcc
CXXFLAGS = -std=c++17 -Wall -Wextra -pthread -O2 -I.
CFLAGS   = -O2

SRC_CPP = main.cpp \
          cache/cache.cpp \
          downloader/downloader.cpp \
          server/http_handler.cpp

SRC_C   = parser/picohttpparser.c

OBJ_CPP = $(SRC_CPP:.cpp=.o)
OBJ_C   = $(SRC_C:.c=.o)

all: proxy

proxy: $(OBJ_CPP) $(OBJ_C)
	$(CXX) $(CXXFLAGS) -o proxy $^

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f proxy $(OBJ_CPP) $(OBJ_C)

.PHONY: all clean