package config

import "testing"

func TestOKDiskRoots(t *testing.T) {
	var r Roots
	r.Set("working", "/drive")
	r.Set("picked", "okdisk://nas/Photos/picked")
	r.Set("backup", "okdisk://NAS:8773/Photos/backup")
	if err := ValidateRoots(r, "/state", "/cache"); err != nil {
		t.Fatal(err)
	}
	for _, p := range []string{"okdisk://NAS:8773/Photos", "okdisk://nas/Photos/picked/other", "okdisk://nas/P/../a", "okdisk:///P", "/a/../b"} {
		r.Set("backup", p)
		if ValidateRoots(r, "/state", "/cache") == nil {
			t.Errorf("accepted %q", p)
		}
	}
}
