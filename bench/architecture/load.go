// load drives one HTTP target and prints one JSON line.
//
//	closed loop: load -c 32 -d 3s URL            (each connection waits for its reply)
//	open loop:   load -rate 500 -c 256 -d 3s URL (requests are due on a clock)
//
// In open-loop mode latency runs from the moment a request was DUE, not from the
// moment a connection became free, so queueing is counted instead of hidden.
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"sort"
	"strings"
	"sync"
	"time"
)

func main() {
	conns := flag.Int("c", 32, "connections")
	rate := flag.Float64("rate", 0, "requests per second; 0 = closed loop")
	dur := flag.Duration("d", 3*time.Second, "duration")
	timeout := flag.Duration("t", 15*time.Second, "per-request timeout")
	method := flag.String("X", "GET", "method")
	body := flag.String("body", "", "JSON body; {n} becomes the request number")
	fresh := flag.Bool("fresh", false, "new TCP connection for every request")
	flag.Parse()
	url := flag.Arg(0)

	client := &http.Client{Timeout: *timeout, Transport: &http.Transport{
		MaxConnsPerHost: *conns, MaxIdleConnsPerHost: *conns, DisableKeepAlives: *fresh, DisableCompression: true}}

	var mu sync.Mutex
	var lat []float64
	codes := map[string]int{}
	var bytes int64
	one := func(n int, due time.Time) {
		target := strings.ReplaceAll(url, "{n}", fmt.Sprint(n%1000000))
		var rd io.Reader
		if *body != "" {
			rd = strings.NewReader(strings.ReplaceAll(*body, "{n}", fmt.Sprint(n)))
		}
		req, err := http.NewRequest(*method, target, rd)
		if err != nil {
			panic(err)
		}
		if *body != "" {
			req.Header.Set("Content-Type", "application/json")
		}
		code, size := "error", int64(0)
		if res, err := client.Do(req); err == nil {
			size, err = io.Copy(io.Discard, res.Body)
			res.Body.Close()
			if err == nil {
				code = fmt.Sprint(res.StatusCode)
			}
		} else if os.IsTimeout(err) {
			code = "timeout"
		}
		ms := float64(time.Since(due).Microseconds()) / 1000
		mu.Lock()
		codes[code]++
		bytes += size
		if strings.HasPrefix(code, "2") {
			lat = append(lat, ms)
		}
		mu.Unlock()
	}

	start := time.Now()
	var wg sync.WaitGroup
	offered := 0
	if *rate > 0 {
		gap := time.Duration(float64(time.Second) / *rate)
		for due := start; due.Before(start.Add(*dur)); due = due.Add(gap) {
			time.Sleep(time.Until(due))
			wg.Add(1)
			go func(n int, due time.Time) { defer wg.Done(); one(n, due) }(offered, due)
			offered++
		}
	} else {
		for w := 0; w < *conns; w++ {
			wg.Add(1)
			go func(w int) {
				defer wg.Done()
				for i := 0; time.Since(start) < *dur; i++ {
					one(w*7919+i, time.Now())
				}
			}(w)
		}
	}
	wg.Wait()
	secs := time.Since(start).Seconds()
	sort.Float64s(lat)
	q := func(p float64) float64 {
		if len(lat) == 0 {
			return -1
		}
		return lat[int(p*float64(len(lat)-1))]
	}
	json.NewEncoder(os.Stdout).Encode(map[string]any{
		"ok": len(lat), "ok_per_s": float64(len(lat)) / secs, "offered": offered, "codes": codes, "seconds": secs,
		"p50": q(.5), "p95": q(.95), "p99": q(.99), "max": q(1), "mb": float64(bytes) / 1e6})
}
