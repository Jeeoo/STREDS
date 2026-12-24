//go:build windows

package depth3d

import (
	"syscall"
	"unsafe"
)

// dmlAdapter: the DirectML device to run the depth model on -- the HIGH-PERFORMANCE graphics chip,
// as its index among the DXGI adapters (DirectML's device id), and its name. A laptop with its
// processor's graphics and an RTX chip lists the processor's first: device 0 ran the model there
// (an RTX 4060 laptop measured 5 pictures a second at depth size 448 -- the RTX does well over 100).
func dmlAdapter() (int, string) {
	dxgi := syscall.NewLazyDLL("dxgi.dll")
	create := dxgi.NewProc("CreateDXGIFactory1")
	if create.Find() != nil {
		return 0, ""
	}
	iidFactory6 := syscall.GUID{Data1: 0xc1b6694f, Data2: 0xff09, Data3: 0x44a9, Data4: [8]byte{0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17}}
	iidAdapter1 := syscall.GUID{Data1: 0x29038f61, Data2: 0x3839, Data3: 0x4626, Data4: [8]byte{0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}}
	var f uintptr
	if r, _, _ := create.Call(uintptr(unsafe.Pointer(&iidFactory6)), uintptr(unsafe.Pointer(&f))); r != 0 || f == 0 {
		return 0, "" // before Windows 10 1803: no GPU preference -- the default
	}
	defer com(f, 2)
	var best uintptr
	// IDXGIFactory6::EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_IDXGIAdapter1)
	if com(f, 29, 0, 2, uintptr(unsafe.Pointer(&iidAdapter1)), uintptr(unsafe.Pointer(&best))) != 0 || best == 0 {
		return 0, ""
	}
	want, name := adapterLUID(best)
	com(best, 2)
	for i := 0; i < 8; i++ { // its place in the plain enumeration (what DirectML's device id counts)
		var a uintptr
		if com(f, 12, uintptr(i), uintptr(unsafe.Pointer(&a))) != 0 || a == 0 { // IDXGIFactory1::EnumAdapters1
			break
		}
		l, _ := adapterLUID(a)
		com(a, 2)
		if l == want {
			return i, name
		}
	}
	return 0, name
}

type dxgiAdapterDesc1 struct {
	Description                                [128]uint16
	VendorID, DeviceID, SubSysID, Revision     uint32
	DedicatedVideo, DedicatedSystem, SharedSys uintptr
	LuidLow                                    uint32
	LuidHigh                                   int32
	Flags                                      uint32
}

func adapterLUID(a uintptr) (uint64, string) {
	var d dxgiAdapterDesc1
	if com(a, 10, uintptr(unsafe.Pointer(&d))) != 0 { // IDXGIAdapter1::GetDesc1
		return 0, ""
	}
	return uint64(d.LuidLow) | uint64(uint32(d.LuidHigh))<<32, syscall.UTF16ToString(d.Description[:])
}

// com: method n of a COM object's vtable
func com(obj uintptr, n int, args ...uintptr) uintptr {
	vt := *(*uintptr)(unsafe.Pointer(obj))
	fn := *(*uintptr)(unsafe.Pointer(vt + uintptr(n)*unsafe.Sizeof(uintptr(0))))
	r, _, _ := syscall.SyscallN(fn, append([]uintptr{obj}, args...)...)
	return r
}
