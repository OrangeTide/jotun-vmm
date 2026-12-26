// gohello.go : a Go runtime smoke test for the guest (M16.5).
//
// A CGO_ENABLED=0 Go binary is a static ELF that carries its own runtime: a
// scheduler with its own threads, a garbage-collected heap built on large
// lazily committed mmap reservations, futex-based synchronisation, and TLS.
// Running one in-guest exercises all of that at once. This program does more
// than print: it fans work across goroutines, pressures the GC with short-lived
// allocations, passes results over a channel, and checks the total, so a silent
// runtime fault shows up as a wrong answer rather than a pass.
//
// Build with `CGO_ENABLED=0 go build`, which this project's `make linux-go`
// target does. An ordinary Go program, not special-cased for the guest.
package main

import (
	"fmt"
	"os"
	"runtime"
	"sync"
)

func main() {
	const workers = 8
	const perWorker = 2000

	var wg sync.WaitGroup
	results := make(chan int, workers)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			sum := 0
			for i := 0; i < perWorker; i++ {
				b := make([]byte, 512) // churn the GC
				b[0] = byte(i)
				sum += int(b[0])
			}
			results <- sum
		}()
	}
	go func() { wg.Wait(); close(results) }()

	total := 0
	for r := range results {
		total += r
	}
	runtime.GC()

	// Each worker sums (i & 0xff) for i in [0, perWorker); all workers are
	// identical, so the total is workers times one worker's sum.
	one := 0
	for i := 0; i < perWorker; i++ {
		one += i & 0xff
	}
	want := workers * one

	if total != want {
		fmt.Printf("go: FAIL total=%d want=%d\n", total, want)
		os.Exit(1)
	}
	fmt.Printf("go: ok workers=%d gomaxprocs=%d total=%d\n",
		workers, runtime.GOMAXPROCS(0), total)
}
