//go:build windows

package main

import (
	"path/filepath"
	"syscall"
	"unsafe"
)

var procDiskFree = syscall.NewLazyDLL("kernel32.dll").NewProc("GetDiskFreeSpaceExW")

// diskSpace: free and total bytes on the drive holding path (the helper's temporary folder), and the drive's name
// ("C:"). 0, 0 when unknown.
func diskSpace(path string) (free, total uint64, drive string) {
	drive = filepath.VolumeName(path)
	p, err := syscall.UTF16PtrFromString(drive + `\`)
	if err != nil {
		return 0, 0, drive
	}
	var avail, tot, totFree uint64
	r, _, _ := procDiskFree.Call(uintptr(unsafe.Pointer(p)), uintptr(unsafe.Pointer(&avail)),
		uintptr(unsafe.Pointer(&tot)), uintptr(unsafe.Pointer(&totFree)))
	if r == 0 {
		return 0, 0, drive
	}
	return avail, tot, drive
}
