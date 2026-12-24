package main

import (
	_ "embed"
	"fmt"
	"os"
	"path/filepath"
)

// The credits and licences of everything built into the helper (made by tools/make_notices.py).
//
//go:embed notices.txt
var notices []byte

// noticesCommand: L + Enter while the helper runs. Too long for the window: written beside the helper.
func noticesCommand() {
	p := filepath.Join(toolDir, "THIRD_PARTY_NOTICES.txt")
	if err := os.WriteFile(p, notices, 0o644); err != nil {
		fmt.Println("Couldn't write the licences:", err)
		return
	}
	fmt.Println("The licences are in", p)
}
