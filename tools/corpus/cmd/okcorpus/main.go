// Command okcorpus builds and checks the local sample corpus (PLAN.md 10.1,
// WP-S0). See tools/corpus/README.md.
package main

import (
	"fmt"
	"os"

	"okphotos/tools/corpus/census"
)

func usage() {
	fmt.Fprint(os.Stderr, `usage: okcorpus <command> [flags]

  mountcheck -drive DIR        show the drive's mount line; fail unless it is read-only
  scan       -drive DIR -out DIR    header census of the drive (refuses a non-ro mount)
  summary    -census FILE      aggregate counts only (safe to publish)
  pick       -drive DIR -census FILE -samples DIR -oracle BIN
                               choose, copy and describe the sample set
  oracle     -samples DIR -oracle BIN   (re)run the LibRaw oracle for every sample
  verify     -samples DIR [-oracle BIN] check the sample set against its manifest
  dump       FILE              IFD structure of one TIFF/DNG/ARW file

Common flags: -mounts FILE (mount table to read instead of the system's)
`)
	os.Exit(2)
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	cmd, args := os.Args[1], os.Args[2:]
	var err error
	switch cmd {
	case "dump":
		if len(args) != 1 {
			usage()
		}
		err = census.Dump(os.Stdout, args[0])
	case "mountcheck":
		err = cmdMountcheck(args)
	case "scan":
		err = cmdScan(args)
	case "summary":
		err = cmdSummary(args)
	case "pick":
		err = cmdPick(args)
	case "oracle":
		err = cmdOracle(args)
	case "verify":
		err = cmdVerify(args)
	default:
		usage()
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "okcorpus %s: %v\n", cmd, err)
		os.Exit(1)
	}
}
