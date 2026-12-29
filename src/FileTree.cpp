#include "FileTree.h"
#include <string>
#include <unordered_map>
#include <io.h>
#include <stdio.h>
#include <windows.h>
#include <sys/stat.h>
#include "tree.hh"
#include "conv.h"

static tree<FILE_ITEM> filesTree;
static tree<FILE_ITEM>::iterator topNode;

// Protected by the file table lock. Key by parent node so moving an entire
// directory only changes its own entry, not the paths of all its descendants.
using FileNode = tree_node_<FILE_ITEM>;
static std::unordered_map<FileNode*, std::unordered_map<std::string, FileNode*>> childrenByName;

static void UnindexChild(FileNode* node)
{
	auto parent = childrenByName.find(node->parent);
	if (parent == childrenByName.end()) return;
	parent->second.erase(node->data.path);
	if (parent->second.empty()) childrenByName.erase(parent);
}

static bool IsChildPath(const std::string &path, const std::string &parent)
{
	return !parent.empty() && path.size() > parent.size() &&
		path.compare(0, parent.size(), parent) == 0 &&
		(EndsInPathSeparator(parent) || path[parent.size()] == '\\');
}

static size_t ChildOffset(const std::string &parent)
{
	return parent.size() + (EndsInPathSeparator(parent) ? 0 : 1);
}

static void UnindexSubtree(FileNode *node)
{
    childrenByName.erase(node);
    for (auto *child = node->first_child; child; child = child->next_sibling)
        UnindexSubtree(child);
}

FileNode* CFileTree::AddItem(const char *absolutePath)
{
    FILE_ITEM item;
    if (auto *parent = findParentNodeFromRootForPath(absolutePath)) {
        const std::string path(absolutePath);
        item.path = path.substr(PathSeparator(path) + 1);
        auto child = filesTree.append_child(tree<FILE_ITEM>::iterator_base(parent), item);
        childrenByName[parent].emplace(item.path, child.node);
        return child.node;
    }

    item.path = absolutePath;
    if (filesTree.empty()) {
        filesTree.set_head(item);
        topNode = filesTree.begin();
    } else {
        topNode = filesTree.insert(topNode, item);
    }
    return topNode.node;
}

void CFileTree::RemoveItem(FileNode *node)
{
    UnindexChild(node);
    UnindexSubtree(node);
    filesTree.erase(tree<FILE_ITEM>::iterator(node));
    topNode = filesTree.empty() ? tree<FILE_ITEM>::iterator() : filesTree.begin();
}

std::vector<FileNode*> CFileTree::RootsUnder(const std::string &parent)
{
	std::vector<FileNode*> roots;
	for (tree<FILE_ITEM>::sibling_iterator it = filesTree.begin(); it != filesTree.end(); ++it)
		if (IsChildPath(it->path, parent)) roots.push_back(it.node);
	return roots;
}

void CFileTree::RenameItem(FileNode* node, const char *absolutePathTo)
{
	tree_node_<FILE_ITEM>* parentNode = findParentNodeFromRootForPath(absolutePathTo);

	if (parentNode != NULL && node != NULL) {
		bool temporaryChild = !parentNode->first_child;
		if (temporaryChild)
			filesTree.append_child(tree<FILE_ITEM>::iterator_base(parentNode), FILE_ITEM{});
		tree<FILE_ITEM>::iterator firstChild = filesTree.begin(parentNode);
		UnindexChild(node);
		filesTree.move_after(firstChild, tree<FILE_ITEM>::iterator(node));
		if (temporaryChild) filesTree.erase(firstChild);

		const std::string path(absolutePathTo);
		node->data.path = path.substr(PathSeparator(path) + 1);
		childrenByName[parentNode].emplace(node->data.path, node);
	}
}

tree_node_<FILE_ITEM>* CFileTree::FindFileItemForPath(const char *absolutePath)
{
	tree_node_<FILE_ITEM>* node = findNodeFromRootWithPath(absolutePath);
	if (node == NULL) {
		return NULL;
	}
	return node;
}

// Source and destination of a rename may belong to different exports.
// The cached root is only a hint, including when resolving a parent.
static bool SelectRoot(const std::string &path)
{
	if (!topNode.node) return false;
	if (path == topNode->path || IsChildPath(path, topNode->path)) return true;
	for (tree<FILE_ITEM>::sibling_iterator it = filesTree.begin(); it != filesTree.end(); ++it) {
		if (path == it->path || IsChildPath(path, it->path)) {
			topNode = it;
			return true;
		}
	}
	return false;
}

tree_node_<FILE_ITEM>* CFileTree::findNodeFromRootWithPath(const char *path)
{
	if (!path) return NULL;
	const std::string requested(path);
	if (!SelectRoot(requested)) return NULL;
	if (requested == topNode->path) return topNode.node;
	return findNodeWithPathFromNode(requested.c_str() + ChildOffset(topNode->path), topNode.node);
}

tree_node_<FILE_ITEM>* CFileTree::findNodeWithPathFromNode(const char *path, tree_node_<FILE_ITEM>* node)
{
	auto parent = childrenByName.find(node);
	if (parent == childrenByName.end()) return NULL;
	const std::string relative(path);
	const size_t separator = PathSeparator(relative, true);
	auto child = parent->second.find(relative.substr(0, separator));
	if (child == parent->second.end()) return NULL;
	if (separator == std::string::npos) return child->second;
	return findNodeWithPathFromNode(path + separator + 1, child->second);
}

tree_node_<FILE_ITEM>* CFileTree::findParentNodeFromRootForPath(const char *path) {
	if (!path) return NULL;
	const std::string requested(path);
	if (!SelectRoot(requested) || requested == topNode->path) return NULL;
	const std::string currentPath = requested.substr(ChildOffset(topNode->path));
	const size_t separator = PathSeparator(currentPath);
	if (separator == std::string::npos) {
		return topNode.node;
	} else {
		return findNodeWithPathFromNode(currentPath.substr(0, separator).c_str(), topNode.node);
	}
}

void CFileTree::GetNodeFullPath(tree_node_<FILE_ITEM>* node, std::string &path)
{
	path.append(node->data.path);
	tree_node_<FILE_ITEM>* parentNode = node->parent;
	while (parentNode != NULL)
	{
		if (!parentNode->data.path.empty() && !EndsInPathSeparator(parentNode->data.path)) path.insert(0, "\\");
		path.insert(0, parentNode->data.path);
		parentNode = parentNode->parent;
	}
}
