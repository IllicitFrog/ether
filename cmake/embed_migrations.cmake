# Embeds *.sql files from <dir> (sorted by filename) as string literals into a
# generated translation unit attached to <target>. Re-run CMake after adding
# migration files (CONFIGURE_DEPENDS re-globs on rebuild).
function(ether_embed_migrations target dir)
  file(GLOB migration_files LIST_DIRECTORIES false CONFIGURE_DEPENDS "${dir}/*.sql")
  list(SORT migration_files)
  if(NOT migration_files)
    message(FATAL_ERROR "no migrations found in ${dir}")
  endif()

  set(body "")
  foreach(path IN LISTS migration_files)
    cmake_path(GET path STEM name)
    file(READ "${path}" sql)
    string(REPLACE "\\" "\\\\" sql "${sql}")
    string(REPLACE "\"" "\\\"" sql "${sql}")
    string(REPLACE "\n" "\\n" sql "${sql}")
    string(APPEND body "    {\"${name}\", \"${sql}\"},\n")
  endforeach()

  set(out "${CMAKE_CURRENT_BINARY_DIR}/embedded_migrations.cpp")
  file(WRITE "${out}"
"#include <ether/db/migrations.hpp>\n\nnamespace ether::db {\n\nstd::span<const migration> embedded_migrations() {\n  static const std::vector<migration> migrations = {\n${body}  };\n  return migrations;\n}\n\n} // namespace ether::db\n")
  target_sources(${target} PRIVATE "${out}")
endfunction()
