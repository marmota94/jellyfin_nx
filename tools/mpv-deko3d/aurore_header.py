"""Add a caller-owned GPU image wrapper without changing the submodule on disk."""
from pathlib import Path
import sys

source = Path("vendor/aurore/library/include/aurore/extern/nanovg/dk_renderer.hpp").read_text()
old = "            int GetId();"
assert source.count(old) == 1
source = source.replace(old, """            void InitializeExternal(const dk::Image& image, int width, int height) {
                m_image = image;
                m_image_descriptor.initialize(m_image);
                m_texture_descriptor = {width, height, NVG_TEXTURE_RGBA, NVG_IMAGE_PREMULTIPLIED};
            }
""" + old)
old = "            int AllocateImageIndex();"
assert source.count(old) == 1
source = source.replace(old, """            int CreateExternalTexture(const dk::Image& image, int width, int height) {
                auto texture = std::make_shared<Texture>(m_next_texture_id++);
                texture->InitializeExternal(image, width, height);
                m_textures.push_back(texture);
                return texture->GetId();
            }
            size_t RegisteredTextureCount() const { return m_textures.size(); }
            size_t DeferredTextureCount() const { return m_textures_to_free.size(); }
""" + old)
target = Path(sys.argv[1]) / "nanovg/dk_renderer.hpp"
target.parent.mkdir(parents=True, exist_ok=True)
if not target.exists() or target.read_text() != source:
    target.write_text(source)
