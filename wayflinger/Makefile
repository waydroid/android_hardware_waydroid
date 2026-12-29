.PHONY: check
check: scene-test seat-test
	./scene-test
	./seat-test

scene-test: scene.c scene.h scene-test.c
	$(CC) $(CFLAGS) -Wall -Wextra -Werror scene.c scene-test.c -o $@

seat-test: seat-test.c seat.c seat.h scene.c scene.h
	$(CC) $(CFLAGS) -Wall -Wextra -Werror -Wno-unused-parameter seat-test.c scene.c -o $@ $(shell pkg-config --cflags --libs wayland-client)
