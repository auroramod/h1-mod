renderdoc = {
	source = path.join(dependencies.basePath, "extra/renderdoc"),
}

function renderdoc.import()
	renderdoc.includes()
end

function renderdoc.includes()
	includedirs {
		renderdoc.source
	}
end

function renderdoc.project()

end

table.insert(dependencies, renderdoc)
