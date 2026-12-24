//go:build !windows

package main

// diskSpace: unknown off Windows (the helper is built for Windows).
func diskSpace(path string) (free, total uint64, drive string) { return 0, 0, "" }
