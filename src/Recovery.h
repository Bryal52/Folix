#pragma once

class QWidget;

// «Недавно удалённые»: finds files deleted from a flash drive, memory card or external disk
// (FAT32, FAT16, exFAT) by reading the disk directly, and copies them to another disk.
// The reading is done by FolixRecover (Contents/MacOS), with admin rights when the disk needs them.
// Mac only for now; on Windows it says so.
namespace Recovery {

void open(QWidget* parent);

} // namespace Recovery
