-- Helpers shared by the translation tasks.
import("core.project.config")
import("lib.detect.find_file")

function find_tool(name)
    config.load()
    local dirs = {}
    local qt = config.get("qt")
    if qt and #qt > 0 then
        table.insert(dirs, path.join(qt, "lib/qt6/bin"))
        table.insert(dirs, path.join(qt, "share/qt6/bin"))
        table.insert(dirs, path.join(qt, "bin"))
        table.insert(dirs, path.join(qt, "libexec"))
    end
    table.join2(dirs, {"/usr/lib/qt6/bin", "/usr/bin", "/opt/homebrew/opt/qt/bin", "/usr/local/opt/qt/bin"})
    if is_host("windows", "msys") then
        local exe = find_file(name .. ".exe", dirs)
        if exe then return exe end
    end
    return find_file(name, dirs)
end

function lupdate()
    return find_tool("lupdate")
end

-- One lupdate scan of the sources, merged into each of `ts_files`.
function lupdate_args(ts_files)
    return table.join({"-locations", "relative", "-no-obsolete", "-extensions", "cpp,hpp,qml,js", "src", "tools", "-ts"},
                      ts_files)
end
