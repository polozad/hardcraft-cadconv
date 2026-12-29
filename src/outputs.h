// The four output files appear whole or not at all: each is written under a
// temporary name beside its target, and only when all of them are finished do
// they move into place, the glb last. So a glb on disk means its sidecars are
// there too, and a run stopped at any moment leaves no half file under a final
// name.
#pragma once

#include <string>
#include <utility>
#include <vector>

class Outputs
{
public:
  Outputs() = default;
  Outputs(const Outputs &) = delete;
  Outputs &operator=(const Outputs &) = delete;
  ~Outputs();                       // a failed run removes what it staged

  // The name to write `path` under for now: `<stem>.<pid>.tmp<ext>`, the same as
  // the python reference's. A consumer that kills the converter looks for it.
  std::string stage(const std::string &path);

  // Every staged file onto its target, in the order staged. Throws when one
  // cannot be placed.
  void publish();

private:
  std::vector<std::pair<std::string, std::string>> staged_;   // (temp, target)
};
