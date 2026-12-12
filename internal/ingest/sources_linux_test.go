package ingest

import (
	"bufio"
	"strings"
	"testing"
)

func TestParseMountinfo(t *testing.T) {
	const info = `22 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p8 rw
98 22 8:17 / /mnt/Arunoda002 ro,relatime shared:50 - exfat /dev/sdb1 ro,fmask=0022
99 22 8:33 / /run/media/me/CARD\040ONE rw,nosuid,nodev shared:51 - vfat /dev/sdc1 rw
100 22 0:50 / /home/me/data rw - ext4 /dev/nvme0n1p2 rw
101 22 8:49 / /media/x rw - - exfat /dev/sdd1 rw
`
	vols, err := parseMountinfo(bufio.NewScanner(strings.NewReader(info)))
	if err != nil {
		t.Fatal(err)
	}
	if len(vols) != 3 || vols[0].path != "/mnt/Arunoda002" || !vols[0].readOnly || vols[0].fsType != "exfat" ||
		vols[1].path != "/run/media/me/CARD ONE" || vols[1].readOnly || vols[1].fsType != "vfat" {
		t.Fatalf("%+v", vols)
	}
}
