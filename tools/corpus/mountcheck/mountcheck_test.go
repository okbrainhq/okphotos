package mountcheck

import (
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

const linuxTable = `/dev/nvme0n1p8 / ext4 rw,noatime 0 0
proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0
/dev/sdb1 /mnt/DriveRO exfat ro,relatime,fmask=0022,dmask=0022,iocharset=utf8,errors=remount-ro 0 0
/dev/sdc1 /mnt/DriveRW exfat rw,relatime,fmask=0022,errors=remount-ro 0 0
/dev/sdd1 /mnt/My\040Drive exfat ro,relatime 0 0
/dev/sde1 /mnt/Nested exfat ro,relatime 0 0
/dev/sdf1 /mnt/Nested/inner ext4 rw,relatime 0 0
/dev/sdg1 /mnt/Stacked exfat ro,relatime 0 0
/dev/sdg1 /mnt/Stacked exfat rw,relatime 0 0
/dev/sdh1 /mnt/DriveROX exfat rw,relatime 0 0
`

func entries(t *testing.T) []Entry {
	t.Helper()
	e, err := ParseLinux(strings.NewReader(linuxTable))
	if err != nil {
		t.Fatal(err)
	}
	return e
}

func TestCheckLinux(t *testing.T) {
	es := entries(t)
	cases := []struct {
		path string
		want error // nil = allowed
	}{
		{"/mnt/DriveRO", nil},
		{"/mnt/DriveRO/", nil},
		{"/mnt/DriveRO/Q2/shoot", nil},
		{"/mnt/DriveRW", ErrNotReadOnly},
		{"/mnt/DriveRW/Q2", ErrNotReadOnly},
		{"/mnt/My Drive", nil},          // octal escape decoded
		{"/mnt/Absent", ErrNotMounted},  // falls through to "/": not its own mount
		{"/mnt/Nested", ErrNotReadOnly}, // ro itself, but a rw mount sits below it
		{"/mnt/Nested/inner", ErrNotReadOnly},
		{"/mnt/Stacked", ErrNotReadOnly},  // last mount on a target wins
		{"/mnt/DriveROX", ErrNotReadOnly}, // prefix of name only, not a path prefix
	}
	for _, c := range cases {
		m, err := Check(es, c.path)
		if c.want == nil {
			if err != nil {
				t.Errorf("%s: unexpected refusal: %v", c.path, err)
			} else if !m.ReadOnly() {
				t.Errorf("%s: returned entry is not ro", c.path)
			}
			continue
		}
		if !errors.Is(err, c.want) {
			t.Errorf("%s: got %v, want %v", c.path, err, c.want)
		}
	}
}

func TestOptionTokenExact(t *testing.T) {
	// "errors=remount-ro" and "rootcontext" must not count as "ro".
	es, _ := ParseLinux(strings.NewReader("/dev/x /mnt/d exfat rw,errors=remount-ro,rootro 0 0\n"))
	if _, err := Check(es, "/mnt/d"); !errors.Is(err, ErrNotReadOnly) {
		t.Fatalf("got %v", err)
	}
}

func TestEmptyTable(t *testing.T) {
	if _, err := Check(nil, "/mnt/DriveRO"); !errors.Is(err, ErrNotMounted) {
		t.Fatalf("got %v", err)
	}
}

func TestParseDarwin(t *testing.T) {
	const out = `/dev/disk3s1s1 on / (apfs, sealed, local, read-only, journaled)
/dev/disk3s5 on /System/Volumes/Data (apfs, local, journaled, nobrowse)
/dev/disk4s1 on /Volumes/Drive RO (exfat, local, nodev, nosuid, read-only, noowners)
/dev/disk5s1 on /Volumes/DriveRW (exfat, local, nodev, nosuid, noowners)
`
	es, err := ParseDarwin(strings.NewReader(out))
	if err != nil || len(es) != 4 {
		t.Fatalf("parse: %v %d", err, len(es))
	}
	if _, err := Check(es, "/Volumes/Drive RO/Q2"); err != nil {
		t.Errorf("ro volume refused: %v", err)
	}
	if _, err := Check(es, "/Volumes/DriveRW"); !errors.Is(err, ErrNotReadOnly) {
		t.Errorf("rw volume: got %v", err)
	}
	// A path on the (read-only) system volume is still not a dedicated mount.
	if _, err := Check(es, "/Users/x"); !errors.Is(err, ErrNotMounted) {
		t.Errorf("root volume: got %v", err)
	}
}

// TestRequireFakeTable runs the full Require path (resolve + table file) with a
// fake mount table that claims a temp directory is a rw mount, then a ro one.
func TestRequireFakeTable(t *testing.T) {
	dir := t.TempDir()
	drive := filepath.Join(dir, "drive")
	if err := os.Mkdir(drive, 0o755); err != nil {
		t.Fatal(err)
	}
	real, err := Resolve(drive)
	if err != nil {
		t.Fatal(err)
	}
	write := func(opts string) string {
		p := filepath.Join(dir, "mounts-"+opts)
		line := "/ / ext4 rw 0 0\n/dev/fake " + strings.ReplaceAll(real, " ", `\040`) + " exfat " + opts + " 0 0\n"
		if runtime.GOOS == "darwin" {
			line = "/dev/fake on " + real + " (exfat, " + opts + ")\n"
		}
		if err := os.WriteFile(p, []byte(line), 0o644); err != nil {
			t.Fatal(err)
		}
		return p
	}
	if _, err := Require(drive, write("rw,relatime")); !errors.Is(err, ErrNotReadOnly) {
		t.Errorf("rw fake mount: got %v", err)
	}
	if _, err := Require(drive, write("ro,relatime")); err != nil {
		t.Errorf("ro fake mount refused: %v", err)
	}
	// A symlink to the drive resolves to the same mount.
	link := filepath.Join(dir, "link")
	if err := os.Symlink(drive, link); err != nil {
		t.Fatal(err)
	}
	if _, err := Require(link, write("ro,relatime")); err != nil {
		t.Errorf("symlink refused: %v", err)
	}
	// A missing path is refused.
	if _, err := Require(filepath.Join(dir, "absent"), write("ro")); !errors.Is(err, ErrNotMounted) {
		t.Errorf("missing path: got %v", err)
	}
}
