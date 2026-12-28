//! A UBI image reader for the two images the flasher meets: the rootfs
//! (the port author's or the kit's) and the stock `system_a.bin` of the
//! backup. The geometry comes from the EC header of the first block; the
//! volume table is looked up in EVERY erase block — in the stock system
//! image of fw 44.90 it sits in blocks 442 and 448, not in the first two
//! as `ubifs::ubi::Dump::parse` assumes.

use anyhow::{anyhow, ensure, Result};
use ubifs::ubi::{
    Dump, EcHeader, UBI_EC_HDR_SIZE, UBI_LAYOUT_VOLUME_ID, UBI_MAX_VOLUMES, UBI_VID_HDR_SIZE,
    UBI_VTBL_RECORD_SIZE, UbiGeometry, VidHeader, VtblRecord,
};

/// NAND geometry of the Mini: a PEB is 64 pages of 2 KiB (+64 B OOB).
pub const PEB_SIZE: u32 = 128 * 1024;
pub const MIN_IO_SIZE: u32 = 2048;

/// Parse a UBI image: the volume table is searched in all blocks.
pub fn parse_dump(raw: &[u8]) -> Result<Dump<'_>> {
    let peb = PEB_SIZE as usize;
    ensure!(raw.len() >= peb * 2, "образ короче двух блоков стирания");
    let ec = EcHeader::parse(&raw[..UBI_EC_HDR_SIZE])
        .map_err(|e| anyhow!("первый блок без EC-заголовка UBI: {e}"))?;
    let geom = UbiGeometry {
        peb_size: PEB_SIZE,
        vid_hdr_offset: ec.vid_hdr_offset,
        data_offset: ec.data_offset,
    };
    ensure!(
        geom.vid_hdr_offset == MIN_IO_SIZE && geom.data_offset == 2 * MIN_IO_SIZE,
        "неродная геометрия UBI: vid_hdr_offset {:#x}, data_offset {:#x}",
        geom.vid_hdr_offset,
        geom.data_offset
    );
    let leb_size = peb - geom.data_offset as usize;
    let max_volumes = ((leb_size / UBI_VTBL_RECORD_SIZE) as u32).min(UBI_MAX_VOLUMES) as usize;
    let mut vtbl: Vec<VtblRecord> = Vec::new();
    let mut seen = [false; 2];
    let mut base = 0usize;
    while base + peb <= raw.len() {
        let at = base + geom.vid_hdr_offset as usize;
        if let Ok(vh) = VidHeader::parse(&raw[at..at + UBI_VID_HDR_SIZE]) {
            let lnum = vh.lnum as usize;
            if vh.vol_id == UBI_LAYOUT_VOLUME_ID && lnum < 2 && !seen[lnum] {
                seen[lnum] = true;
                let data = &raw[base + geom.data_offset as usize..base + peb];
                for r in 0..(data.len() / UBI_VTBL_RECORD_SIZE).min(max_volumes) {
                    let slot = &data[r * UBI_VTBL_RECORD_SIZE..];
                    // the erased tail of the table block is not a record
                    if slot.iter().all(|&b| b == 0xff) {
                        break;
                    }
                    let rec = VtblRecord::parse(slot)?;
                    if vtbl.len() <= r {
                        vtbl.resize(r + 1, VtblRecord::empty());
                    }
                    if rec.reserved_pebs != 0 {
                        vtbl[r] = rec;
                    }
                }
            }
        }
        base += peb;
    }
    ensure!(seen[0] || seen[1], "в образе нет тома таблицы UBI (layout volume)");
    Ok(Dump { raw, geom, vtbl })
}

#[cfg(test)]
mod tests {
    use super::*;
    use ubifs::ubi::{UBI_VID_DYNAMIC, UBI_VID_STATIC};

    /// One PEB: an EC header and, optionally, a VID header.
    fn peb(vid: Option<(u32, u32)>, vol_type: u8) -> Vec<u8> {
        let mut b = vec![0xff; PEB_SIZE as usize];
        let ec = EcHeader {
            ec: 1,
            vid_hdr_offset: MIN_IO_SIZE,
            data_offset: 2 * MIN_IO_SIZE,
            image_seq: 7,
        };
        b[..UBI_EC_HDR_SIZE].copy_from_slice(&ec.to_bytes());
        if let Some((vol_id, lnum)) = vid {
            let vh = VidHeader {
                vol_type,
                copy_flag: 0,
                compat: 0,
                vol_id,
                lnum,
                data_size: 0,
                used_ebs: 0,
                data_pad: 0,
                data_crc: 0,
            };
            b[MIN_IO_SIZE as usize..MIN_IO_SIZE as usize + UBI_VID_HDR_SIZE]
                .copy_from_slice(&vh.to_bytes());
        }
        b
    }

    /// A volume-table PEB of the layout volume with one record.
    fn layout_peb(lnum: u32, name: &str, reserved: u32) -> Vec<u8> {
        let mut b = peb(Some((UBI_LAYOUT_VOLUME_ID, lnum)), UBI_VID_STATIC);
        let mut rec = VtblRecord::empty();
        rec.reserved_pebs = reserved;
        rec.vol_type = UBI_VID_DYNAMIC;
        rec.alignment = 1;
        let bytes = name.as_bytes();
        rec.name[..bytes.len()].copy_from_slice(bytes);
        rec.name_len = bytes.len() as u16;
        let at = 2 * MIN_IO_SIZE as usize;
        b[at..at + UBI_VTBL_RECORD_SIZE].copy_from_slice(&rec.to_bytes());
        b
    }

    #[test]
    fn volume_table_is_found_wherever_it_lies() {
        // empty blocks first (the stock system image), the table in the middle
        let mut raw = Vec::new();
        raw.extend(peb(None, 0));
        raw.extend(peb(None, 0));
        raw.extend(peb(Some((0, 0)), UBI_VID_DYNAMIC));
        raw.extend(layout_peb(0, "rootfs", 500));
        raw.extend(peb(Some((0, 1)), UBI_VID_DYNAMIC));
        raw.extend(layout_peb(1, "rootfs", 500));
        let dump = parse_dump(&raw).unwrap();
        let vols = dump.volumes();
        assert_eq!(vols.len(), 1);
        assert_eq!((vols[0].0, vols[0].1.as_str()), (0, "rootfs"));
        let lebs = dump.volume_lebs(0);
        assert_eq!(lebs.len(), 2);
        assert!(lebs.iter().all(|l| l.is_some()));
    }

    #[test]
    fn an_image_without_a_table_is_refused() {
        let mut raw = Vec::new();
        raw.extend(peb(None, 0));
        raw.extend(peb(None, 0));
        let err = parse_dump(&raw).err().unwrap().to_string();
        assert!(err.contains("таблицы"), "{err}");
    }
}
