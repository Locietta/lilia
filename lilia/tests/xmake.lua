set_default(false)

for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "test-*"))) do
    local name = path.basename(dir)
    target(name)
        set_kind("binary")
        set_group("test")
        add_files(path.join(name, "main.cpp"))
        add_deps("lilia-core")
        add_tests("default")
    target_end()
end
