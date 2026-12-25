const COMMANDS: &[&str] = &["host_info", "host_stat", "host_read", "host_write", "host_remove", "host_mkdir", "host_rename", "host_list", "host_headers"];

fn main() {
    tauri_plugin::Builder::new(COMMANDS).build();
}
