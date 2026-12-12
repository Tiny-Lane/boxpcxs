use crate::TranslatedRecord;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, BufWriter, Read, Seek, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};

const HEADER_BYTES: usize = 48;
const INDEX_ENTRY_BYTES: usize = 68;
const PADDING: [u8; 3] = [0; 3];
// PackCache::Open's on-disk limits. Check before staging an unusable file.
const MAX_RECORDS: usize = 250_000;
const RECORD_HEADER_BYTES: usize = 108;
const MAX_RECORD_BYTES: usize = 8 * 1024 * 1024;

pub(crate) struct PackLayout {
    header: [u8; HEADER_BYTES],
    index: Vec<[u8; INDEX_ENTRY_BYTES]>,
    size: u64,
}

fn padding(bytes: usize) -> &'static [u8] {
    &PADDING[..(4 - bytes % 4) % 4]
}

impl PackLayout {
    pub(crate) fn new(
        records: &[TranslatedRecord],
        target_flags: u32,
        view_heap_limit: u32,
        raw_views_base: u32,
    ) -> io::Result<Self> {
        let invalid = |why| io::Error::new(io::ErrorKind::InvalidData, why);
        if records.is_empty() || records.len() > MAX_RECORDS {
            return Err(invalid("pack record count outside the runtime format"));
        }
        let index_offset = HEADER_BYTES as u64;
        let payload_offset = index_offset + (records.len() * INDEX_ENTRY_BYTES) as u64;
        let mut header = [0; HEADER_BYTES];
        header[..8].copy_from_slice(b"PCSHPK01");
        header[8..12].copy_from_slice(&1u32.to_le_bytes());
        header[12..16].copy_from_slice(&(records.len() as u32).to_le_bytes());
        header[16..20].copy_from_slice(&target_flags.to_le_bytes());
        header[20..24].copy_from_slice(&view_heap_limit.to_le_bytes());
        header[24..28].copy_from_slice(&raw_views_base.to_le_bytes());
        header[32..40].copy_from_slice(&index_offset.to_le_bytes());
        header[40..48].copy_from_slice(&payload_offset.to_le_bytes());

        let mut index = Vec::with_capacity(records.len());
        let mut offset = payload_offset;
        let mut previous_key = None;
        for record in records {
            let key = (record.stage, record.sha256);
            if previous_key.is_some_and(|prev| prev >= key) {
                return Err(invalid(
                    "pack keys must be unique and sorted by stage and SHA-256",
                ));
            }
            previous_key = Some(key);
            let len = record.record_bytes.len();
            if !(RECORD_HEADER_BYTES..=MAX_RECORD_BYTES).contains(&len) {
                return Err(invalid("record size outside the runtime format"));
            }

            let mut entry = [0; INDEX_ENTRY_BYTES];
            entry[..32].copy_from_slice(&record.sha256);
            entry[32..48].copy_from_slice(&record.dxbc_hash);
            entry[48..52].copy_from_slice(&record.stage.to_le_bytes());
            entry[52..56].copy_from_slice(&record.feature_mask.to_le_bytes());
            entry[56..64].copy_from_slice(&offset.to_le_bytes());
            entry[64..68].copy_from_slice(&(len as u32).to_le_bytes());
            index.push(entry);
            offset += (len + padding(len).len()) as u64;
        }
        Ok(Self {
            header,
            index,
            size: offset,
        })
    }

    pub(crate) fn size(&self) -> u64 {
        self.size
    }

    fn chunks<'a>(&'a self, records: &'a [TranslatedRecord]) -> impl Iterator<Item = &'a [u8]> {
        std::iter::once(self.header.as_slice())
            .chain(self.index.iter().map(|entry| entry.as_slice()))
            .chain(records.iter().flat_map(|record| {
                [
                    record.record_bytes.as_slice(),
                    padding(record.record_bytes.len()),
                ]
            }))
    }

    fn write_to(&self, records: &[TranslatedRecord], out: &mut impl Write) -> io::Result<()> {
        for bytes in self.chunks(records) {
            out.write_all(bytes)?;
        }
        out.flush()
    }

    fn verify(&self, records: &[TranslatedRecord], file: &mut File) -> io::Result<()> {
        if file.metadata()?.len() != self.size {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "staged pack size differs",
            ));
        }
        file.rewind()?;
        let mut reader = BufReader::with_capacity(1 << 20, file);
        let mut buffer = vec![0; 64 * 1024];
        // Compare the actual bytes with the selected inventory without a
        // second pack parser or another in-memory copy of the payload.
        let mut offset = 0u64;
        for bytes in self.chunks(records) {
            for chunk in bytes.chunks(buffer.len()) {
                let actual = &mut buffer[..chunk.len()];
                reader.read_exact(actual)?;
                if actual != chunk {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("staged pack differs at offset {offset}"),
                    ));
                }
                offset += chunk.len() as u64;
            }
        }
        if reader.read(&mut [0])? != 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "unexpected staged pack tail",
            ));
        }
        Ok(())
    }

    pub(crate) fn publish(
        &self,
        destination: &Path,
        records: &[TranslatedRecord],
        mode: PublishMode,
    ) -> io::Result<()> {
        let (staged, mut file) = StagedPack::create(destination)?;
        self.write_to(records, &mut BufWriter::with_capacity(1 << 20, &mut file))?;
        self.finish(staged, file, destination, records, mode)
    }

    fn finish(
        &self,
        staged: StagedPack,
        mut file: File,
        destination: &Path,
        records: &[TranslatedRecord],
        mode: PublishMode,
    ) -> io::Result<()> {
        // Keep the path guard live until the file closes, including on
        // Windows when syncing or verification fails.
        let validation = file
            .sync_all()
            .and_then(|()| self.verify(records, &mut file));
        drop(file);
        validation?;
        staged.publish(destination, mode)
    }
}

#[derive(Clone, Copy)]
pub(crate) enum PublishMode {
    Replace,
    FreshOnly,
}

struct StagedPack(PathBuf);

impl StagedPack {
    fn create(destination: &Path) -> io::Result<(Self, File)> {
        static SEQUENCE: AtomicUsize = AtomicUsize::new(0);
        let name = destination.file_name().ok_or_else(|| {
            io::Error::new(
                io::ErrorKind::InvalidInput,
                "pack destination needs a filename",
            )
        })?;
        let parent = destination
            .parent()
            .filter(|p| !p.as_os_str().is_empty())
            .unwrap_or_else(|| Path::new("."));
        loop {
            let sequence = SEQUENCE.fetch_add(1, Ordering::Relaxed);
            let filename = format!(".pcsh-{}-{sequence}.tmp", std::process::id());
            if name.eq_ignore_ascii_case(std::ffi::OsStr::new(&filename)) {
                continue;
            }
            let path = parent.join(filename);
            match OpenOptions::new()
                .read(true)
                .write(true)
                .create_new(true)
                .open(&path)
            {
                Ok(file) => return Ok((Self(path), file)),
                Err(err) if err.kind() == io::ErrorKind::AlreadyExists => continue,
                Err(err) => return Err(err),
            }
        }
    }

    fn publish(self, destination: &Path, mode: PublishMode) -> io::Result<()> {
        match mode {
            // Same-volume replacement keeps the old file intact if Windows
            // denies a rename because another process has the pack open.
            PublishMode::Replace => fs::rename(&self.0, destination),
            // Creating a new hard link atomically refuses a concurrently
            // published destination. An existence check followed by rename
            // would let a partial candidate overwrite a complete pack.
            PublishMode::FreshOnly => fs::hard_link(&self.0, destination),
        }
    }
}

impl Drop for StagedPack {
    fn drop(&mut self) {
        if let Err(err) = fs::remove_file(&self.0)
            && err.kind() != io::ErrorKind::NotFound
        {
            eprintln!("WARN: remove staged pack {}: {err}", self.0.display());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{HwStage, has_mesh_pair, mesh_pair_key, stage_code};
    use std::io::SeekFrom;

    struct TestDir(PathBuf);

    impl TestDir {
        fn new() -> Self {
            static SEQUENCE: AtomicUsize = AtomicUsize::new(0);
            loop {
                let id = SEQUENCE.fetch_add(1, Ordering::Relaxed);
                let path = std::env::temp_dir()
                    .join(format!("pcsh-transaction-{}-{id}", std::process::id()));
                match fs::create_dir(&path) {
                    Ok(()) => return Self(path),
                    Err(err) if err.kind() == io::ErrorKind::AlreadyExists => continue,
                    Err(err) => panic!("create test directory: {err}"),
                }
            }
        }

        fn destination(&self) -> PathBuf {
            self.0.join("test.pcshp")
        }

        fn assert_no_staging_files(&self) {
            assert_eq!(fs::read_dir(&self.0).unwrap().count(), 1);
        }
    }

    impl Drop for TestDir {
        fn drop(&mut self) {
            let _ = fs::remove_file(self.destination());
            let _ = fs::remove_file(self.0.join("summary.txt"));
            let _ = fs::remove_dir(&self.0);
        }
    }

    fn record(stage: HwStage, sha256: [u8; 32], tag: u8) -> TranslatedRecord {
        TranslatedRecord {
            sha256,
            dxbc_hash: [tag; 16],
            stage: stage_code(stage),
            feature_mask: 0,
            dxil_size: 32,
            source_file: String::new(),
            name: String::new(),
            record_bytes: vec![tag; RECORD_HEADER_BYTES + 32 + usize::from(tag)],
            half_views: Vec::new(),
            table_spans: Default::default(),
        }
    }

    fn sample() -> (PackLayout, Vec<TranslatedRecord>) {
        let records = vec![
            record(HwStage::Cs, [1; 32], 1),
            record(HwStage::Ms, [2; 32], 2),
        ];
        let layout = PackLayout::new(&records, 0x2020, 499_999, 500_000).unwrap();
        (layout, records)
    }

    #[test]
    fn publishes_exact_pack_bytes() {
        let dir = TestDir::new();
        let destination = dir.destination();
        let (layout, records) = sample();
        fs::write(&destination, b"previous bytes").unwrap();
        layout
            .publish(&destination, &records, PublishMode::Replace)
            .unwrap();
        let actual = fs::read(&destination).unwrap();
        let payload = HEADER_BYTES + 2 * INDEX_ENTRY_BYTES;
        let second_record = payload + 144;
        assert_eq!(&actual[..8], b"PCSHPK01");
        assert_eq!(&actual[8..16], &[1, 0, 0, 0, 2, 0, 0, 0]);
        assert_eq!(&actual[32..40], &(HEADER_BYTES as u64).to_le_bytes());
        assert_eq!(&actual[40..48], &(payload as u64).to_le_bytes());
        assert_eq!(&actual[48..80], &[1; 32]);
        assert_eq!(&actual[104..112], &(payload as u64).to_le_bytes());
        assert_eq!(&actual[172..180], &(second_record as u64).to_le_bytes());
        assert_eq!(
            &actual[payload..payload + 141],
            records[0].record_bytes.as_slice()
        );
        assert_eq!(&actual[payload + 141..second_record], &[0; 3]);
        assert_eq!(
            &actual[second_record..second_record + 142],
            records[1].record_bytes.as_slice()
        );
        assert_eq!(&actual[second_record + 142..], &[0; 2]);
        dir.assert_no_staging_files();
    }

    #[test]
    fn partial_candidate_cannot_replace_a_pack() {
        let dir = TestDir::new();
        let destination = dir.destination();
        let (layout, records) = sample();
        layout
            .publish(&destination, &records, PublishMode::FreshOnly)
            .unwrap();
        fs::write(&destination, b"concurrent complete generation").unwrap();
        assert!(
            layout
                .publish(&destination, &records, PublishMode::FreshOnly)
                .is_err()
        );
        assert_eq!(
            fs::read(&destination).unwrap(),
            b"concurrent complete generation"
        );
        dir.assert_no_staging_files();
    }

    #[test]
    fn filtered_translation_requires_its_own_output_and_cannot_replace_a_pack() {
        use std::process::ExitCode;

        let full = TestDir::new();
        let (layout, records) = sample();
        layout.publish(&full.destination(), &records, PublishMode::Replace).unwrap();
        let full_bytes = fs::read(full.destination()).unwrap();
        let summary = full.0.join("summary.txt");
        fs::write(&summary, b"full report").unwrap();

        assert!(crate::prepare_filtered_output(&full.0, "test.pcshp", None).is_err());
        let subset = &records[..1];
        let subset_layout = || PackLayout::new(subset, 0x2020, 499_999, 500_000);
        assert_eq!(crate::publish_translation(
            &full.destination(), subset_layout(), subset, true, false,
        ), ExitCode::FAILURE);
        assert_eq!(fs::read(full.destination()).unwrap(), full_bytes);
        assert_eq!(fs::read(summary).unwrap(), b"full report");

        let diagnostic = TestDir::new();
        fs::remove_dir(&diagnostic.0).unwrap();
        assert!(crate::prepare_filtered_output(&diagnostic.0, "../test.pcshp", None).is_err());
        assert!(!diagnostic.0.exists());
        crate::prepare_filtered_output(&diagnostic.0, "test.pcshp", Some(&full.0)).unwrap();
        assert_eq!(crate::publish_translation(
            &diagnostic.destination(), subset_layout(), subset, true, false,
        ), ExitCode::SUCCESS);
        let candidate = fs::read(diagnostic.destination()).unwrap();
        assert_eq!(&candidate[12..16], &1u32.to_le_bytes());
        diagnostic.assert_no_staging_files();
    }

    #[test]
    fn filtered_translation_never_creates_missing_manifest_output() {
        let dir = TestDir::new();
        let excluded = dir.0.join("missing-parent").join("manifest");
        let alternate = dir.0.join("missing-parent").join(".").join("manifest");
        let err = crate::prepare_filtered_output(&alternate, "test.pcshp", Some(&excluded))
            .expect_err("a fresh destination cannot be the manifest output");
        assert_eq!(err.kind(), io::ErrorKind::InvalidInput);
        assert!(!dir.0.join("missing-parent").exists());
    }

    #[test]
    fn successfully_published_partial_translation_still_reports_failure() {
        use std::process::ExitCode;

        let dir = TestDir::new();
        let (layout, records) = sample();
        let subset = &records[..1];
        let subset_layout = PackLayout::new(subset, 0x2020, 499_999, 500_000);
        assert_eq!(crate::publish_translation(
            &dir.destination(), subset_layout, subset, false, true,
        ), ExitCode::FAILURE);
        let candidate = fs::read(dir.destination()).unwrap();
        assert_eq!(&candidate[12..16], &1u32.to_le_bytes());

        assert_eq!(crate::publish_translation(
            &dir.destination(), Ok(layout), &records, false, false,
        ), ExitCode::SUCCESS);
        let complete = fs::read(dir.destination()).unwrap();
        assert_eq!(&complete[12..16], &2u32.to_le_bytes());
        dir.assert_no_staging_files();
    }

    #[test]
    fn invalid_staged_bytes_never_reach_destination() {
        let dir = TestDir::new();
        let destination = dir.destination();
        fs::write(&destination, b"previous bytes").unwrap();
        let (layout, records) = sample();
        for offset in [
            3,
            HEADER_BYTES + 60,
            HEADER_BYTES + 2 * INDEX_ENTRY_BYTES + 4,
        ] {
            let (staged, mut file) = StagedPack::create(&destination).unwrap();
            layout.write_to(&records, &mut file).unwrap();
            file.seek(SeekFrom::Start(offset as u64)).unwrap();
            file.write_all(&[0xFD]).unwrap();
            assert!(
                layout
                    .finish(staged, file, &destination, &records, PublishMode::Replace)
                    .is_err()
            );
            assert_eq!(fs::read(&destination).unwrap(), b"previous bytes");
            dir.assert_no_staging_files();
        }
    }

    struct WriteUntil<'a> {
        file: &'a mut File,
        remaining: usize,
    }

    impl Write for WriteUntil<'_> {
        fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
            if self.remaining == 0 {
                return Err(io::Error::other("injected disk exhaustion"));
            }
            let count = self.file.write(&bytes[..bytes.len().min(self.remaining)])?;
            self.remaining -= count;
            Ok(count)
        }

        fn flush(&mut self) -> io::Result<()> {
            self.file.flush()
        }
    }

    #[test]
    fn write_failure_in_any_section_leaves_old_pack() {
        let dir = TestDir::new();
        let destination = dir.destination();
        fs::write(&destination, b"previous bytes").unwrap();
        let (layout, records) = sample();
        for remaining in [
            5,
            HEADER_BYTES + 10,
            HEADER_BYTES + 2 * INDEX_ENTRY_BYTES + 15,
        ] {
            let (staged, mut file) = StagedPack::create(&destination).unwrap();
            let mut output = WriteUntil {
                file: &mut file,
                remaining,
            };
            assert!(layout.write_to(&records, &mut output).is_err());
            drop(file);
            drop(staged);
            assert_eq!(fs::read(&destination).unwrap(), b"previous bytes");
            dir.assert_no_staging_files();
        }
    }

    #[cfg(windows)]
    #[test]
    fn a_reader_denied_delete_leaves_both_pack_views_intact() {
        use std::os::windows::fs::OpenOptionsExt;
        let dir = TestDir::new();
        let destination = dir.destination();
        fs::write(&destination, b"previous bytes").unwrap();
        // A reader with FILE_SHARE_READ only blocks replacement. The packer
        // must report Windows' failure without truncating the reader's file.
        let mut reader = OpenOptions::new()
            .read(true)
            .share_mode(1)
            .open(&destination)
            .unwrap();
        let (layout, records) = sample();
        assert!(
            layout
                .publish(&destination, &records, PublishMode::Replace)
                .is_err()
        );
        let mut bytes = Vec::new();
        reader.read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"previous bytes");
        assert_eq!(fs::read(&destination).unwrap(), b"previous bytes");
        dir.assert_no_staging_files();
    }

    #[test]
    fn linked_mesh_pair_requires_both_requested_stages() {
        let mesh = [1; 32];
        let pixel = [2; 32];
        let key = mesh_pair_key(&mesh, &pixel);
        let mesh_record = record(HwStage::Ms, key, 1);
        assert!(!has_mesh_pair(
            std::slice::from_ref(&mesh_record),
            &mesh,
            &pixel
        ));
        let pair = [record(HwStage::Ps, key, 2), mesh_record];
        assert!(has_mesh_pair(&pair, &mesh, &pixel));
        assert!(!has_mesh_pair(&pair, &mesh, &[3; 32]));
    }
}
