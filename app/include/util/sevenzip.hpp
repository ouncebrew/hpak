#pragma once

#include <string>
#include <vector>

class SevenZip
{
public:
  explicit SevenZip(const std::string& path);
  ~SevenZip();
  void Close();

  bool IsValid();
  int ExtractAll(const std::string& dirToExtract);
  std::vector<std::string> PathDump();

private:
  bool Open();

  std::string archivePath;
  void* archive; // CSzArEx*, owned
  void* stream;  // seekable file stream, owned
  bool opened;
};
